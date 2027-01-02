# Factory MAC lookup helpers shared by 05-factory-macs and 11-mt76-caldata.
#
# Both F673AV9a and GM630 keep a TAGH0201 "paramtag" file in the read-only
# JFFS2 "parameter" partition: a chain of 12-byte TLVs
#   +0 tag (u16 LE)  +2 len (6)  +4 len (6)  +6 MAC (6 bytes)
# with tag 0x0100=LAN, 0x0101=WAN, 0x0102=2.4G, 0x0103=5G.

. /lib/functions/system.sh

# $1 = tag in LE hex ("0201"=0x0102); whole paramtag hex on stdin.
# Returns the last matching MAC (later TAGH0201 groups override earlier).
paramtag_mac() {
	LC_ALL=C awk -v want="$1" '
	{
		n = length($0)
		for (i = 1; i + 24 <= n; i += 2) {
			if (substr($0, i + 4, 4) == "0600" &&
			    substr($0, i + 8, 4) == "0600" &&
			    substr($0, i, 4) == want) {
				m = substr($0, i + 12, 12)
				result = ""
				for (k = 1; k <= 11; k += 2)
					result = result (k == 1 ? "" : ":") substr(m, k, 2)
			}
		}
		if (result != "") print result
	}'
}

# Read a 6-byte MAC at a byte offset in a raw paramtag file, canonicalized.
paramtag_mac_at() {
	hexdump -v -s "$1" -n 6 -e '5/1 "%02x:" 1/1 "%02x"' "$2" 2>/dev/null
}

# A usable factory MAC is unicast, non-zero, non-broadcast and not one of the
# generic MediaTek template addresses shared by every uncalibrated unit
# (00:0c:43:26:60:00 / 00:0c:43:26:60:40 for the 2.4G/5G reference EEPROMs).
valid_mac() {
	case "$1" in
	""|00:00:00:00:00:00|ff:ff:ff:ff:ff:ff|\
	00:0c:43:26:60:00|00:0c:43:26:60:40) return 1 ;;
	esac
	[ $((0x${1%%:*} & 1)) -eq 0 ]
}

# Patch a 6-byte MAC at MT_EE_MAC_ADDR (0x4) in a raw EEPROM file.
patch_mac() {
	local file="$1" mac="$2" hex b oct=""
	hex=$(echo "$mac" | tr -d ':')
	while [ -n "$hex" ]; do
		b=$((0x${hex%${hex#??}}))
		oct="$oct\\$(printf '%03o' "$b")"
		hex=${hex#??}
	done
	printf "$oct" | dd of="$file" bs=1 seek=4 conv=notrunc 2>/dev/null
}

# Mount the read-only JFFS2 "parameter" partition once (MTD *block* device;
# mounting /dev/mtdN fails with -15 ENOTBLK) and copy its "paramtag" file to
# /tmp/paramtag.bin. All MAC lookups then read this single cache.
PARAMTAG_CACHE=/tmp/paramtag.bin

load_paramtag() {
	local dir=/tmp/paramtag_mnt part

	part=$(find_mtd_part parameter)
	[ -n "$part" ] || return 1

	mkdir -p "$dir"
	if ! grep -qs " $dir " /proc/mounts; then
		mount -t jffs2 -o ro "$part" "$dir" 2>/dev/null || {
			umount "$dir" 2>/dev/null
			rmdir "$dir" 2>/dev/null
			return 1
		}
	fi

	[ -r "$dir/paramtag" ] || {
		umount "$dir" 2>/dev/null
		rmdir "$dir" 2>/dev/null
		return 1
	}

	cp "$dir/paramtag" "$PARAMTAG_CACHE" 2>/dev/null
	umount "$dir" 2>/dev/null
	rmdir "$dir" 2>/dev/null
	[ -s "$PARAMTAG_CACHE" ]
}

# Unified factory MAC lookup for both F673AV9a and GM630.
# Scan by tag first; if the tag chain is absent, fall back to the fixed
# offsets verified on GM630 (0xf5/0x101/0x10d/0x119).
# $1 = "lan"|"wan"|"24"|"5g"; prints the MAC or returns non-zero.
factory_mac() {
	local what="$1" tag at mac

	[ -s "$PARAMTAG_CACHE" ] || load_paramtag || return 1

	case "$what" in
	lan) tag="0001"; at="0xf5"  ;;
	wan) tag="0101"; at="0x101" ;;
	24)  tag="0201"; at="0x10d" ;;
	5g)  tag="0301"; at="0x119" ;;
	*) return 1 ;;
	esac

	mac=$(hexdump -v -e '1/1 "%02x"' "$PARAMTAG_CACHE" | paramtag_mac "$tag")
	if valid_mac "$mac"; then
		echo "$mac"
		return 0
	fi
	mac=$(paramtag_mac_at "$at" "$PARAMTAG_CACHE")
	if valid_mac "$mac"; then
		echo "$mac"
		return 0
	fi
	return 1
}
