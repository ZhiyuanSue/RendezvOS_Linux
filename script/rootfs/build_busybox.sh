#!/usr/bin/env bash
# Cross-build static busybox and install applets into rootfs/bin/.
#
# Configuration (see busybox.net FAQ + Buildroot/OE practice):
#   make O=$BB_BUILD defconfig
#   enable CONFIG_STATIC=y
#   disable CONFIG_TC (Linux 6.8+ kernel headers dropped CBQ UAPI; tc.c won't build)
#   make O=$BB_BUILD CROSS_COMPILE=... CC=...   (silentoldconfig runs during build)
#
# Caching (busybox is stable; avoid rebuild after make config / clean):
#   Out-of-tree objects live under .cache/busybox-$ARCH/ (not wiped by make clean).
#   A stamp records ARCH / toolchain / config knobs. Matching stamp + binary →
#   skip compile and only refresh rootfs/bin/ applets.
#   Force a full rebuild: FORCE_BUSYBOX=1 (or BUSYBOX_REBUILD=1).
#
# Prerequisites (host): busybox source tree, cross gcc for ARCH.
#
# Usage:
#   ARCH=x86_64 script/rootfs/build_busybox.sh
#   ARCH=aarch64 BUSYBOX_SRC=/path/to/busybox-1.36.1 script/rootfs/build_busybox.sh
#
# After this, run script/rootfs/build_cpio.sh to refresh rootfs.cpio.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
ARCH="${ARCH:-x86_64}"
ROOTFS_DIR="${ROOTFS_DIR:-$ROOT_DIR/rootfs}"
BUSYBOX_SRC="${BUSYBOX_SRC:-$ROOT_DIR/third_party/busybox}"
BUSYBOX_VERSION="${BUSYBOX_VERSION:-1.36.1}"
BUSYBOX_AUTO_FETCH="${BUSYBOX_AUTO_FETCH:-0}"
# Default: install every applet symlink from `busybox --list` (except tc, off in config).
# Set BUSYBOX_FULL=0 for the old small demo set.
BUSYBOX_FULL="${BUSYBOX_FULL:-1}"
FORCE_BUSYBOX="${FORCE_BUSYBOX:-${BUSYBOX_REBUILD:-0}}"
# Stamp schema; increment when install/config policy changes in a way that must rebuild.
BUSYBOX_STAMP_REV="2"

fetch_busybox_source() {
	local tarball="/tmp/busybox-${BUSYBOX_VERSION}.tar.bz2"
	local url="https://busybox.net/downloads/busybox-${BUSYBOX_VERSION}.tar.bz2"
	local extract_dir="$ROOT_DIR/third_party/busybox-${BUSYBOX_VERSION}"

	echo "Fetching busybox ${BUSYBOX_VERSION} ..."
	mkdir -p "$ROOT_DIR/third_party"
	if ! curl -fsSL -o "$tarball" "$url"; then
		echo "ERROR: failed to download $url" >&2
		return 1
	fi
	rm -rf "$extract_dir"
	tar -C "$ROOT_DIR/third_party" -xjf "$tarball"
	rm -f "$tarball"
	mv "$extract_dir" "$BUSYBOX_SRC"
}

if [[ ! -d "$BUSYBOX_SRC" ]]; then
	if [[ "$BUSYBOX_AUTO_FETCH" == "1" ]]; then
		fetch_busybox_source || exit 1
	else
		cat >&2 <<EOF
ERROR: busybox source not found at: $BUSYBOX_SRC

Options:
  1. Re-run with auto-fetch (make user sets BUSYBOX_AUTO_FETCH=1), or:
       BUSYBOX_AUTO_FETCH=1 ARCH=$ARCH script/rootfs/build_busybox.sh
  2. Download manually, e.g.:
       mkdir -p $ROOT_DIR/third_party
       curl -L -o /tmp/busybox.tar.bz2 https://busybox.net/downloads/busybox-${BUSYBOX_VERSION}.tar.bz2
       tar -C $ROOT_DIR/third_party -xjf /tmp/busybox.tar.bz2
       mv $ROOT_DIR/third_party/busybox-${BUSYBOX_VERSION} $BUSYBOX_SRC
  3. Or set BUSYBOX_SRC=/path/to/your/busybox

Then re-run this script.
EOF
		exit 1
	fi
fi

case "$ARCH" in
x86_64) CROSS_PREFIX="${CROSS_PREFIX:-x86_64-linux-gnu-}" ;;
aarch64) CROSS_PREFIX="${CROSS_PREFIX:-aarch64-linux-gnu-}" ;;
riscv64) CROSS_PREFIX="${CROSS_PREFIX:-riscv64-linux-gnu-}" ;;
*)
	echo "ERROR: unsupported ARCH=$ARCH" >&2
	exit 1
	;;
esac

CC="${CC:-${CROSS_PREFIX}gcc}"

apply_busybox_config_tweaks() {
	local cfg="$1"

	# Static binary (defconfig defaults to dynamic on some versions).
	sed -i.bak \
		-e 's/^CONFIG_STATIC=.*/CONFIG_STATIC=y/' \
		-e 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/' \
		"$cfg" 2>/dev/null || \
	sed -i '' \
		-e 's/^CONFIG_STATIC=.*/CONFIG_STATIC=y/' \
		-e 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/' \
		"$cfg"

	# tc applet: CBQ constants removed in Linux 6.8+ UAPI (busybox #15934).
	# Networking Utilities -> tc must be off when using modern kernel headers.
	sed -i.bak \
		-e 's/^CONFIG_TC=y/# CONFIG_TC is not set/' \
		-e 's/^CONFIG_TC=m/# CONFIG_TC is not set/' \
		"$cfg" 2>/dev/null || \
	sed -i '' \
		-e 's/^CONFIG_TC=y/# CONFIG_TC is not set/' \
		-e 's/^CONFIG_TC=m/# CONFIG_TC is not set/' \
		"$cfg"

	if [[ -x "$BUSYBOX_SRC/scripts/config" ]]; then
		KCONFIG_CONFIG="$cfg" "$BUSYBOX_SRC/scripts/config" --disable TC
	fi
}

busybox_stamp_text() {
	local cc_id="missing"
	if command -v "${CC}" >/dev/null 2>&1; then
		# One line; enough to invalidate cache when the cross gcc changes.
		cc_id="$("${CC}" --version 2>/dev/null | head -n1 || echo unknown)"
	fi
	cat <<EOF
stamp_rev=${BUSYBOX_STAMP_REV}
arch=${ARCH}
cross_prefix=${CROSS_PREFIX}
cc=${CC}
cc_id=${cc_id}
busybox_src=${BUSYBOX_SRC}
busybox_version=${BUSYBOX_VERSION}
busybox_full=${BUSYBOX_FULL}
config_static=y
config_tc=n
EOF
}

# List applets from a (possibly cross) busybox binary without requiring
# native exec of the target ELF.
busybox_list_applets() {
	local bb_bin="$1"
	local out=""

	if out="$("$bb_bin" --list 2>/dev/null)"; then
		printf '%s\n' "$out"
		return 0
	fi
	# Cross-built ELF on host: try qemu-user.
	case "${ARCH}" in
	aarch64)
		if command -v qemu-aarch64 >/dev/null 2>&1; then
			qemu-aarch64 "$bb_bin" --list 2>/dev/null && return 0
		fi
		;;
	riscv64)
		if command -v qemu-riscv64 >/dev/null 2>&1; then
			qemu-riscv64 "$bb_bin" --list 2>/dev/null && return 0
		fi
		;;
	esac
	return 1
}

install_busybox_applets() {
	local bb_bin="$1"
	local applet
	local list

	mkdir -p "$ROOTFS_DIR/bin"
	install -m 755 "$bb_bin" "$ROOTFS_DIR/bin/busybox"
	(
		cd "$ROOTFS_DIR/bin"
		# Drop stale symlinks from a prior full --install run.
		for f in *; do
			if [[ "$f" != "busybox" ]]; then
				rm -f "$f"
			fi
		done

		if [[ "${BUSYBOX_FULL}" == "1" ]]; then
			list="$(busybox_list_applets ./busybox)" || list=""
			if [[ -z "$list" ]]; then
				echo "WARNING: cannot list busybox applets for ARCH=${ARCH}; using minimal set" >&2
				list="ls sh ash cat echo pwd true false test mkdir mount umount readlink stat ln cp mv rm clear uname env sleep sed"
			fi
			for applet in $list; do
				if [[ "$applet" == "busybox" ]]; then
					continue
				fi
				ln -sf busybox "$applet"
			done
		else
			# Minimal bring-up set (BUSYBOX_FULL=0).
			for applet in ls sh ash cat echo pwd true false test mkdir mount umount \
				readlink stat ln cp mv rm clear uname env sleep sed; do
				ln -sf busybox "$applet"
			done
		fi
	)

	echo "Installed busybox to $ROOTFS_DIR/bin/"
	echo "  $(find "$ROOTFS_DIR/bin" -maxdepth 1 | wc -l | tr -d ' ') entries (busybox + applets)"

	# Stage-B-regular: /init is busybox (Linux initramfs style), not a stub ELF.
	ln -sfn bin/busybox "$ROOTFS_DIR/init"
	echo "Installed $ROOTFS_DIR/init -> bin/busybox"
}

if ! command -v "${CC}" >/dev/null 2>&1; then
	echo "ERROR: cross compiler not found: $CC" >&2
	exit 1
fi

# Survive `make clean` / `make config` (they wipe build/). Old path was build/busybox-$ARCH.
BB_BUILD="${BUSYBOX_BUILD_DIR:-$ROOT_DIR/.cache/busybox-$ARCH}"
BB_STAMP="$BB_BUILD/.rendezvos_busybox.stamp"
BB_BIN="$BB_BUILD/busybox"
mkdir -p "$BB_BUILD"

EXPECTED_STAMP="$(busybox_stamp_text)"
NEED_BUILD=1
STAMP_TMP="$(mktemp)"
printf '%s\n' "$EXPECTED_STAMP" >"$STAMP_TMP"
trap 'rm -f "$STAMP_TMP"' EXIT

if [[ "$FORCE_BUSYBOX" == "1" ]]; then
	echo "FORCE_BUSYBOX=1: rebuilding busybox for $ARCH ..."
	make -C "$BUSYBOX_SRC" O="$BB_BUILD" distclean 2>/dev/null || true
elif [[ -x "$BB_BIN" && -f "$BB_STAMP" ]] && cmp -s "$STAMP_TMP" "$BB_STAMP"; then
	echo "INFO: reusing cached busybox ($BB_BIN); skip compile"
	NEED_BUILD=0
else
	if [[ -x "$BB_BIN" ]]; then
		echo "INFO: busybox cache stale or incomplete; rebuilding for $ARCH ..."
	else
		echo "INFO: no cached busybox binary; building for $ARCH ..."
	fi
fi

if [[ "$NEED_BUILD" == "1" ]]; then
	if [[ ! -f "$BB_BUILD/.config" ]]; then
		echo "Configuring busybox (static, no tc) for $ARCH ..."
		make -C "$BUSYBOX_SRC" O="$BB_BUILD" defconfig
		apply_busybox_config_tweaks "$BB_BUILD/.config"
	else
		# Keep existing .config; re-apply required tweaks (idempotent).
		apply_busybox_config_tweaks "$BB_BUILD/.config"
	fi

	# busybox 1.36 kconfig has no olddefconfig; `make` below runs silentoldconfig.
	make -C "$BUSYBOX_SRC" O="$BB_BUILD" -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
		CROSS_COMPILE="$CROSS_PREFIX" CC="$CC"

	cp "$STAMP_TMP" "$BB_STAMP"
fi

if [[ ! -x "$BB_BIN" ]]; then
	echo "ERROR: busybox binary missing after build: $BB_BIN" >&2
	exit 1
fi

install_busybox_applets "$BB_BIN"
