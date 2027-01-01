REQUIRE_IMAGE_METADATA=1

# The ZTE bootloader (cspboot) boots slot 0 (0x700000-0x2700000 on the chip)
# when its kernel starts with a 32-byte ZTE slot marker and a slot header
# below slot 1 holds the kernel's length and CRC32.  With a rootfs length of
# 0 in the header it checks nothing else.  Otherwise it falls back to the
# stock firmware in slot 1.
#
# Slot 0 holds the kernel and the trailer. UBI is above slot 1: cspboot
# mistakes its erase-counter headers for boot headers and stops scanning
# after two headers, so it must find both genuine slot headers first.
#
# Header layout (little endian):
#   0x34 kernel length (uImage, without the 32-byte marker)
#   0x3c kernel CRC32
#   0x40 rootfs length (0: no rootfs to check)
#   0xa4 CRC32 of header bytes 0x00..0xa3
#   0xf4 header magic
#   0x1f4 image serial
#
# The bootloader boots slot 0 first only while its serial is at least
# slot 1's.

H3600_MARKER="33333333cccccccc88888888dddddddd"
H3600_HDR_MAGIC="333333336666666699999999cccccccc"

# h3600_do_upgrade runs in the sysupgrade stage2 ramfs, which only has the
# tools listed in /lib/upgrade/stage2 (no head, no tr): use dd instead.

h3600_trailer_template() {
	# The first 512 bytes of the factory slot-0 trailer (V9.0.24P5_HOP,
	# ZXHN H1600V9), with the length and CRC fields zeroed.  The rest of
	# the block stays erased.
	printf '\000\000\000\000\000\000\000\000\146\002\000\000\010\000\000\000\126\071\056\060\056\062\064\120\065\137\110\117\120\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\001\000\000\000\000\000\230\001\000\000\000\000\064\002\000\000\000\000\000\000'
	printf '\000\000\000\000\024\002\066\000\000\000\000\000\000\000\160\000\000\000\000\002\000\000\000\000\000\000\000\001\000\000\160\002'
	printf '\000\000\000\002\000\000\000\000\000\000\000\001\132\130\110\116\040\110\061\066\060\060\126\071\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\001\000\000\000'
	printf '\001\000\000\000\000\000\000\000\062\060\062\061\061\061\061\060\061\062\062\060\065\060\000\000\000\000\000\000\377\377\377\377'
	printf '\377\377\377\377\000\000\000\010\000\000\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\063\063\063\063\146\146\146\146\231\231\231\231'
	printf '\314\314\314\314\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	printf '\000\000\160\000\000\000\160\002\000\000\160\002\000\000\160\004\000\000\000\000\002\000\000\000\000\000\000\000\035\314\131\253'
}

h3600_crc32() {
	# CRC32 of stdin, printed as 4 raw little-endian bytes.  The gzip
	# trailer carries the standard CRC32 of the uncompressed data.
	gzip -c | tail -c 8 | dd bs=4 count=1 2>/dev/null
}

h3600_u32le() {
	local v="$1"

	printf "\\$(printf %03o $((v & 0xff)))\\$(printf %03o $(((v >> 8) & 0xff)))"
	printf "\\$(printf %03o $(((v >> 16) & 0xff)))\\$(printf %03o $(((v >> 24) & 0xff)))"
}

h3600_put() {
	# h3600_put <file> <offset>: copy stdin into <file> at <offset>
	dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}

h3600_hex() {
	# h3600_hex <file> <offset> <count>: <count> bytes at <offset> as hex
	dd if="$1" bs=1 skip="$2" count="$3" 2>/dev/null | hexdump -v -e '1/1 "%02x"'
}

h3600_header_serial() {
	# h3600_header_serial <file> <offset>: print the serial of the valid
	# image header at <offset>, nothing if there is none
	local file="$1" off="$2"

	[ "$(h3600_hex "$file" $((off + 0xf4)) 16)" = "$H3600_HDR_MAGIC" ] || return
	[ "$(dd if="$file" bs=1 skip="$off" count=$((0xa4)) 2>/dev/null |
		h3600_crc32 | hexdump -v -e '1/1 "%02x"')" = \
		"$(h3600_hex "$file" $((off + 0xa4)) 4)" ] || return
	dd if="$file" bs=1 skip=$((off + 0x1f4)) count=4 2>/dev/null |
		hexdump -v -e '1/4 "%u"'
}

h3600_partition_serial() {
	# The serial of a valid header in the named physical partition
	local dev size ebs off=0 s

	dev=/dev/mtd$(find_mtd_index "$1")
	[ -c "$dev" ] || return
	size=$(cat /sys/class/mtd/"${dev##*/}"/size)
	ebs=$(cat /sys/class/mtd/"${dev##*/}"/erasesize)
	while [ "$off" -lt "$size" ]; do
		s=$(h3600_header_serial "$dev" "$off")
		[ -n "$s" ] && echo "$s" && return
		off=$((off + ebs))
	done
}

h3600_check_image() {
	local tar_file="$1" board_dir magic ubi klen

	[ "$#" -eq 1 ] || return 1
	[ "$(get_magic_long "$tar_file")" = "73797375" ] || {
		echo "Invalid image: expected an H3600 sysupgrade archive"
		return 1
	}

	ubi=$(find_mtd_index ubi)
	[ -n "$ubi" ] &&
		[ "$(cat /sys/class/mtd/mtd"$ubi"/offset)" = "$((0x4700000))" ] &&
		[ "$(cat /sys/class/mtd/mtd"$ubi"/size)" = "$((0x3900000))" ] || {
		echo "Boot the matching initramfs over TFTP before migrating to UBI"
		return 1
	}

	nand_do_platform_check "zte_zxhn-h3600" "$tar_file" || return 1

	board_dir=$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')
	case "$board_dir" in
	sysupgrade-zte_zxhn-h3600/|sysupgrade-zte,zxhn-h3600/) ;;
	*)
		echo "Invalid image: expected the H3600 archive directory"
		return 1
		;;
	esac
	magic=$(tar xf "$tar_file" "${board_dir%/}/kernel" -O | dd bs=16 count=1 2>/dev/null | hexdump -v -e '16/1 "%02x"')
	[ "$magic" = "$H3600_MARKER" ] || {
		echo "Invalid image: kernel lacks the ZTE slot marker"
		return 1
	}
	magic=$(tar xf "$tar_file" "${board_dir%/}/kernel" -O | \
		dd bs=1 skip=32 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')
	[ "$magic" = "27051956" ] || {
		echo "Invalid image: expected a uImage after the ZTE slot marker"
		return 1
	}
	klen=$(tar xf "$tar_file" "${board_dir%/}/kernel" -O | wc -c)
	[ "$klen" -gt 96 ] && [ "$klen" -le "$((0x400000))" ] || {
		echo "Invalid image: kernel does not fit its 4 MiB partition"
		return 1
	}
	[ "$(identify_tar "$tar_file" cat "${board_dir%/}/root")" = squashfs ] || {
		echo "Invalid image: expected squashfs for the UBI rootfs volume"
		return 1
	}

	return 0
}

h3600_do_upgrade() {
	local tar_file="$1"
	local board_dir kernel serial stock_serial klen trailer=/tmp/h3600-trailer.bin

	board_dir=$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')
	kernel="${board_dir%/}/kernel"

	# Keep the layout guard even when sysupgrade was invoked with -F.
	h3600_check_image "$tar_file" || nand_do_upgrade_failed

	# Both genuine headers must precede UBI in the boot-loader scan.
	# Keep slot 0's serial at least as high as stock's, also on migration.
	stock_serial=$(h3600_partition_serial stock)
	[ -n "$stock_serial" ] || {
		echo "No valid stock-slot header found; refusing to write flash"
		nand_do_upgrade_failed
	}
	serial=$(h3600_partition_serial trailer)
	[ -n "$serial" ] || serial=2
	[ "$serial" -ge "$stock_serial" ] || serial="$stock_serial"

	# Migration runs from the new initramfs. Clear the old rootfs and
	# any misplaced UBI headers before sealing the new slot header.
	# Normal upgrades leave the already-erased gap alone.
	if [ -z "$(rootfs_type)" ]; then
		mtd erase slot0_gap || nand_do_upgrade_failed
	fi

	# Invalidate slot 0 first.  If the upgrade is interrupted, the
	# bootloader then falls back to slot 1 instead of booting a
	# half-written kernel.
	mtd erase trailer || nand_do_upgrade_failed

	# The kernel into its partition, the rootfs into its UBI volume
	nand_do_flash_file "$tar_file" || nand_do_upgrade_failed

	# The erased block supplies the 0xff fill of the header block.
	dd if=/dev/mtd"$(find_mtd_index trailer)" of="$trailer" bs=131072 count=1 2>/dev/null
	[ "$(wc -c < "$trailer")" = 131072 ] || nand_do_upgrade_failed
	h3600_trailer_template | h3600_put "$trailer" 0
	h3600_u32le "$serial" | h3600_put "$trailer" $((0x1f4))
	klen=$(($(tar xf "$tar_file" "$kernel" -O | wc -c) - 32))
	h3600_u32le "$klen" | h3600_put "$trailer" $((0x34))
	tar xf "$tar_file" "$kernel" -O | tail -c +33 | h3600_crc32 | h3600_put "$trailer" $((0x3c))
	h3600_u32le 0 | h3600_put "$trailer" $((0x40))
	dd if="$trailer" bs=$((0xa4)) count=1 2>/dev/null | h3600_crc32 | h3600_put "$trailer" $((0xa4))

	echo "Sealing trailer..."
	mtd write "$trailer" trailer || nand_do_upgrade_failed

	nand_do_upgrade_success
}

# --- ZTE ZXHN GM630 (ZX279128S): kernel in kernel1 MTD slot (ZTE gen-B
# header), rootfs in a UBI container on the "ubi_data" MTD partition.
# The UBI image holds the standard OpenWrt volumes: "rootfs" (squashfs)
# and "rootfs_data" (autoresize overlay).  nand_upgrade_tar() writes the
# gen-B kernel to kernel1 and the squashfs into the UBI rootfs volume.
GM630_UBIPART="ubi_data"
GM630_KERNPART="kernel1"

gm630_initramfs_prepare() {
	# When booted from the initramfs (first migration, or recovery), the
	# ubi_data partition may still hold stock JFFS2/plugin_data or a stale
	# UBI.  Reformat it so nand_upgrade_prepare_ubi() starts from a clean
	# container.  On a running system (rootfs_type="ubi") leave it alone:
	# nand_upgrade_prepare_ubi() already recreates the volumes in place.
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	local mtdnum="$(find_mtd_index "$GM630_UBIPART")"
	[ -n "$mtdnum" ] || {
		echo "unable to find mtd partition $GM630_UBIPART"
		return 1
	}

	ubidetach -m "$mtdnum" 2>/dev/null || :
	ubiformat "/dev/mtd$mtdnum" -y || {
		echo "failed to format $GM630_UBIPART"
		return 1
	}
	return 0
}

gm630_check_image() {
	local tar_file="$1" board_dir magic fs

	[ "$#" -eq 1 ] || return 1

	# Verifies the tar/CONTROL structure and that root is a known type.
	nand_do_platform_check zte_zxhn-gm630 "$tar_file" || return 1

	board_dir="$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"

	# kernel must carry the ZTE gen-B slot marker followed by a uImage
	magic="$(tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | \
		dd bs=16 count=1 2>/dev/null | hexdump -v -e '16/1 "%02x"')"
	[ "$magic" = "999999994444444455555555aaaaaaaa" ] || {
		echo "Invalid image: kernel lacks the ZTE gen-B header"
		return 1
	}
	magic="$(tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | \
		dd bs=1 skip=480 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
	[ "$magic" = "27051956" ] || {
		echo "Invalid image: expected a uImage after the gen-B header"
		return 1
	}

	# root must be a squashfs (goes into the UBI rootfs volume)
	fs="$(identify_tar "$tar_file" cat "$board_dir/root")"
	[ "$fs" = "squashfs" ] || {
		echo "Invalid image: expected squashfs for the UBI rootfs volume"
		return 1
	}
	return 0
}

gm630_do_upgrade() {
	local tar_file="$1"

	gm630_check_image "$tar_file" || nand_do_upgrade_failed
	gm630_initramfs_prepare || nand_do_upgrade_failed

	CI_KERNPART="$GM630_KERNPART"
	CI_UBIPART="$GM630_UBIPART"
	CI_ROOTPART="rootfs"

	nand_do_upgrade "$tar_file"
}


# --- ZTE F673AV9A "JFFS2" variant (ZX27912x, 256 MiB SPI-NAND): the stock
# 32 MiB kernel1 slot is split into an 8 MiB "kernel" MTD partition (ZTE head
# + JFFS2 volume holding "0uImage", which U-Boot extracts by name) and a
# 24 MiB "ubi" MTD partition holding the rootfs UBI container.  Other stock
# partitions (kernel2, osgi1, osgi2, plugin_data) are left untouched.  Same
# squashfs-on-UBI layout as GM630: volume "rootfs" (squashfs) + "rootfs_data"
# (autoresize overlay).  The default zte_zxhn-f673av9a stays on FIT + big
# nand-ubi below.
ZTE_SPI_UBIPART="ubi"
ZTE_SPI_KERNPART="kernel"

zte_spi_ubi_initramfs_prepare() {
	# From initramfs (first migration / recovery) the ubi partition may still
	# hold the tail of the stock kernel1 JFFS2 or a stale UBI; reformat it so
	# the volume recreation in nand_upgrade_prepare_ubi() starts clean. On a
	# running system (rootfs_type="ubi") leave it alone.
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	local mtdnum="$(find_mtd_index "$ZTE_SPI_UBIPART")"
	[ -n "$mtdnum" ] || {
		echo "unable to find mtd partition $ZTE_SPI_UBIPART"
		return 1
	}

	ubidetach -m "$mtdnum" 2>/dev/null || :
	ubiformat "/dev/mtd$mtdnum" -y || {
		echo "failed to format $ZTE_SPI_UBIPART"
		return 1
	}
	return 0
}

zte_spi_ubi_check_image() {
	local tar_file="$1" board="$2" board_dir magic fs

	[ "$#" -eq 2 ] || return 1

	# Verifies tar/CONTROL structure and that root is a known type.
	nand_do_platform_check "$board" "$tar_file" || return 1

	board_dir="$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"

	# kernel must carry the ZTE 0x140/gen-B header magic
	magic="$(tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | \
		dd bs=16 count=1 2>/dev/null | hexdump -v -e '16/1 "%02x"')"
	[ "$magic" = "999999994444444455555555aaaaaaaa" ] || {
		echo "Invalid image: kernel lacks the ZTE header"
		return 1
	}
	# ...and a JFFS2 volume at 0x20000 holding the "0uImage" U-Boot loads.
	magic="$(tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | \
		dd bs=1 skip=131072 count=2 2>/dev/null | hexdump -v -e '2/1 "%02x"')"
	[ "$magic" = "8519" ] || {
		echo "Invalid image: expected a JFFS2 volume at 0x20000"
		return 1
	}

	# root must be a squashfs (goes into the UBI rootfs volume)
	fs="$(identify_tar "$tar_file" cat "$board_dir/root")"
	[ "$fs" = "squashfs" ] || {
		echo "Invalid image: expected squashfs for the UBI rootfs volume"
		return 1
	}
	return 0
}

zte_spi_ubi_do_upgrade() {
	local tar_file="$1"

	zte_spi_ubi_check_image "$tar_file" "$2" || nand_do_upgrade_failed
	zte_spi_ubi_initramfs_prepare || nand_do_upgrade_failed

	CI_KERNPART="$ZTE_SPI_KERNPART"
	CI_UBIPART="$ZTE_SPI_UBIPART"
	CI_ROOTPART="rootfs"

	nand_do_upgrade "$tar_file"
}

f673av9a_jffs2_check_image() { zte_spi_ubi_check_image "$1" zte_zxhn-f673av9a-jffs2; }
f673av9a_jffs2_do_upgrade()  { zte_spi_ubi_do_upgrade "$1" zte_zxhn-f673av9a-jffs2; }

# --- ZTE ZXHN F673AV9A / ZXHN F653GV9 (ZX27912x, 256 MiB SPI-NAND): 大分区
# nand-ubi。kernel 是 0x1a00000 上的裸 FIT(.itb)（U-Boot 侧 bootm
# <addr>#config-1，配置名由镜像里的 ITS 给出），rootfs 在 0x2a00000 起的
# 同一个动态 UBI 里：ubi0:rootfs（squashfs，ubiblock 挂载）+
# ubi0:rootfs_data（ubifs 覆盖层）。原厂 kernel2/osgi1/osgi2/plugin_data
# 已并进这个 UBI，所以这里既没有 ZTE 0x140/gen-B 头，也没有 JFFS2 内核槽，
# 走标准 nand_do_upgrade。两板的差别只在 board 名上。
#
# 注意：F653GV9 和默认 F673AV9a 用这套大分区；老"kernel1 槽拆分 + ubi
# 容器"布局只剩上面的 zte_zxhn-f673av9a-jffs2 变体在用，走 zte_spi_ubi_*。
NAND_UBI_KERNPART="kernel"
NAND_UBI_UBIPART="ubi"
NAND_UBI_KERNEL_MAX=$((0x1000000))	# kernel 分区 16 MiB

nand_ubi_initramfs_prepare() {
	# 从 initramfs 首次刷写/恢复时，ubi 分区里可能还是原厂
	# kernel2/osgi1/osgi2/plugin_data 的裸数据（或一个旧 UBI），先整块
	# ubiformat，让 nand_upgrade_prepare_ubi() 从干净的容器开始建卷。
	# 已运行在新系统上（rootfs_type="ubi"）时不动，交给它原地重建卷。
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	local mtdnum="$(find_mtd_index "$NAND_UBI_UBIPART")"
	[ -n "$mtdnum" ] || {
		echo "unable to find mtd partition $NAND_UBI_UBIPART"
		return 1
	}

	ubidetach -m "$mtdnum" 2>/dev/null || :
	ubiformat "/dev/mtd$mtdnum" -y || {
		echo "failed to format $NAND_UBI_UBIPART"
		return 1
	}
	return 0
}

# $1 = sysupgrade tar, $2 = board name（zte_zxhn-f673av9a / zte_zxhn-f653gv9）
nand_ubi_check_image() {
	local tar_file="$1" board="$2" board_dir magic ksz fs

	[ "$#" -eq 2 ] || return 1

	# Verifies tar/CONTROL structure and that root is a known type.
	nand_do_platform_check "$board" "$tar_file" || return 1

	board_dir="$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"

	# kernel 必须是 FIT/ITB（0xd00dfeed 魔数），U-Boot 直接 bootm
	magic="$(tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | \
		dd bs=4 count=1 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
	[ "$magic" = "d00dfeed" ] || {
		echo "Invalid image: kernel is not a FIT (.itb)"
		return 1
	}

	ksz="$( (tar xOf "$tar_file" "$board_dir/kernel" 2>/dev/null | wc -c) 2>/dev/null )"
	case "$ksz" in
	""|*[!0-9]*) ksz=0 ;;
	esac
	if [ "$ksz" -le 0 ] || [ "$ksz" -gt "$NAND_UBI_KERNEL_MAX" ]; then
		echo "Invalid image: kernel FIT is $ksz bytes, kernel partition is $NAND_UBI_KERNEL_MAX"
		return 1
	fi

	# root 必须是 squashfs（写进 UBI 的 rootfs 卷）
	fs="$(identify_tar "$tar_file" cat "$board_dir/root")"
	[ "$fs" = "squashfs" ] || {
		echo "Invalid image: expected squashfs for the UBI rootfs volume"
		return 1
	}
	return 0
}

nand_ubi_do_upgrade() {
	local tar_file="$1" board="$2"

	nand_ubi_check_image "$tar_file" "$board" || nand_do_upgrade_failed
	nand_ubi_initramfs_prepare || nand_do_upgrade_failed

	CI_KERNPART="$NAND_UBI_KERNPART"
	CI_UBIPART="$NAND_UBI_UBIPART"
	CI_ROOTPART="rootfs"

	nand_do_upgrade "$tar_file"
}

zxhn_f673av9a_check_image() { nand_ubi_check_image "$1" zte_zxhn-f673av9a; }
zxhn_f653gv9_check_image()  { nand_ubi_check_image "$1" zte_zxhn-f653gv9; }
zxhn_f673av9a_do_upgrade()  { nand_ubi_do_upgrade "$1" zte_zxhn-f673av9a; }
zxhn_f653gv9_do_upgrade()   { nand_ubi_do_upgrade "$1" zte_zxhn-f653gv9; }

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	zte,zxhn-h3600)
		h3600_check_image "$1"
		return $?
		;;
	zte,zxhn-gm630)
		gm630_check_image "$1"
		return $?
		;;
	zte,zxhn-f673av9a)
		zxhn_f673av9a_check_image "$1"
		return $?
		;;
	zte,zxhn-f673av9a-jffs2)
		f673av9a_jffs2_check_image "$1"
		return $?
		;;
	zte,zxhn-f653gv9)
		zxhn_f653gv9_check_image "$1"
		return $?
		;;
	esac

	return 0
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	zte,zxhn-h3600)
		h3600_do_upgrade "$1"
		;;
	zte,zxhn-gm630)
		gm630_do_upgrade "$1"
		;;
	zte,zxhn-f673av9a)
		zxhn_f673av9a_do_upgrade "$1"
		;;
	zte,zxhn-f673av9a-jffs2)
		f673av9a_jffs2_do_upgrade "$1"
		;;
	zte,zxhn-f653gv9)
		zxhn_f653gv9_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
