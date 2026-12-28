#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
ZTE ZXHN F673AV9a (ZX279128S, U-Boot V2.2.0P2N19, CMCC_K419) 0x140 Firmware Packer.

Verified directly against live mtd6_kernel1.bin (V2.2.0P1N66) and mtd7_kernel2.bin
(V2.2.0P2N3) backups from a 256 MiB Micron SPI-NAND F673AV9a:

  Header size  : 320 bytes (0x140)
  Magic [0x00] : 99999999 44444444 55555555 aaaaaaaa
  Version[0x24]: ASCII version string (up to 28 bytes)
  [0x40]       : 1 (u32 LE)
  [0x44]       : 0x02000000 + total_size (heuristic matching vendor images)
  [0x48]       : total_size - 0x140 (payload length, u32 LE)
  [0x4c]       : 0x140 (header length, u32 LE)
  [0x50]       : IEEE 802.3 CRC32 over image[0x140 : total_size] (u32 LE)
  [0x58]       : total_size (128 KiB aligned, u32 LE)
  [0x60..0x80] : Slot geometry <8I>: (0x01a00000, 0x02000000, 0, 0,
                                      0x03a00000, 0x02000000, 0, 0)
  [0x80..0xa0] : Banner containing "CMCC_K419" (zxboot checks this substring!)
  [0xa0]       : 1 (u32 LE)
  [0xa8]       : 0x01f20040 + total_size (u32 LE, matches mtd6/mtd7 formula)
  [0xb0]       : 0x01f20000 (u32 LE)
  [0xb4]       : total_size (u32 LE)
  [0xc8]       : 0x00000c01 (u32 LE, matches mtd6/mtd7; u-boot flag stays 0)
  [0xdc]       : 1 (u32 LE)
  [0xe0]       : IEEE 802.3 CRC32 over header[0x14 : 0xe0] (u32 LE)
  [0xe4..0xf8] : ASCII timestamp YYYYMMDDHHMMSS
  [0xf8..0x100]: 0xff * 8

Layout inside Slot 0 (kernel1 @ 0x01a00000, 32 MiB):
  [0x000000 .. 0x000140): 0x140 container header
  [0x000140 .. fit_end ): FIT image (.itb): kernel@1GPON (zImage @ 0x40008000)
                          + fdt@128s (dtb @ 0x48000000), conf@128s
  [jffs_off .. +0x20000): 128 KiB JFFS2 marker block (for zxboot get_jffs2_offset)
  [0x500000 .. total_sz): OpenWrt SquashFS rootfs, 0xFF-padded to 128 KiB boundary
"""

import argparse
import datetime
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HEADER_SIZE = 0x140
ERASE_BLOCK = 0x20000
KERNEL_REGION_SIZE = 0x500000
SLOT_MAX_SIZE = 0x2000000

OUTER_MAGIC = bytes.fromhex("999999994444444455555555aaaaaaaa")
FIT_MAGIC = bytes.fromhex("d00dfeed")
SQUASHFS_MAGIC = b"hsqs"

SLOT_GEOMETRY = struct.pack(
    "<8I",
    0x01A00000, 0x02000000, 0x00000000, 0x00000000,  # Slot 0: kernel1
    0x03A00000, 0x02000000, 0x00000000, 0x00000000,  # Slot 1: kernel2
)


def crc32_u32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def put_str(buf: bytearray, offset: int, max_len: int, text: str) -> None:
    raw = text.encode("ascii")
    if len(raw) >= max_len:
        raise ValueError(f"String {text!r} too long for {max_len}-byte field at 0x{offset:03x}")
    buf[offset : offset + max_len] = b"\x00" * max_len
    buf[offset : offset + len(raw)] = raw


def build_header(
    total_size: int,
    payload_crc: int,
    version: str = "V2.2.0-OpenWrt",
    banner: str = "ZXHN CMCC_K419 UNI OpenWrt",
    build_date: str | None = None,
) -> bytes:
    if total_size <= HEADER_SIZE or total_size % ERASE_BLOCK != 0:
        raise ValueError(f"total_size must be 128 KiB aligned and > 0x140, got 0x{total_size:x}")
    if "CMCC_K419" not in banner:
        raise ValueError("banner must contain 'CMCC_K419' for stock U-Boot zxboot")
    if build_date is None:
        build_date = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d%H%M%S")

    hdr = bytearray(HEADER_SIZE)
    hdr[0x00:0x10] = OUTER_MAGIC
    put_str(hdr, 0x24, 28, version)
    struct.pack_into("<I", hdr, 0x40, 1)
    struct.pack_into("<I", hdr, 0x44, 0x02000000 + total_size)
    struct.pack_into("<I", hdr, 0x48, total_size - HEADER_SIZE)
    struct.pack_into("<I", hdr, 0x4C, HEADER_SIZE)
    struct.pack_into("<I", hdr, 0x50, payload_crc)
    struct.pack_into("<I", hdr, 0x58, total_size)
    hdr[0x60:0x80] = SLOT_GEOMETRY
    put_str(hdr, 0x80, 32, banner)
    struct.pack_into("<I", hdr, 0xA0, 1)
    struct.pack_into("<I", hdr, 0xA8, 0x01F20040 + total_size)
    struct.pack_into("<I", hdr, 0xB0, 0x01F20000)
    struct.pack_into("<I", hdr, 0xB4, total_size)
    struct.pack_into("<I", hdr, 0xC8, 0x00000C01)
    struct.pack_into("<I", hdr, 0xDC, 1)
    put_str(hdr, 0xE4, 20, build_date)
    hdr[0xF8:0x100] = b"\xFF" * 8
    struct.pack_into("<I", hdr, 0x100, 0x10000000)
    struct.pack_into("<H", hdr, 0x104, 0xFFFF)
    struct.pack_into("<H", hdr, 0x106, 0x0001)

    hdr_crc = crc32_u32(hdr[0x14:0xE0])
    struct.pack_into("<I", hdr, 0xE0, hdr_crc)
    return bytes(hdr)


def verify_image(data: bytes, label: str = "image") -> bool:
    if len(data) < HEADER_SIZE:
        print(f"ERROR: {label} shorter than 0x140 bytes", file=sys.stderr)
        return False
    hdr = data[:HEADER_SIZE]
    magic_ok = hdr[0x00:0x10] == OUTER_MAGIC
    total_sz = struct.unpack_from("<I", hdr, 0x58)[0]
    hdr_len = struct.unpack_from("<I", hdr, 0x4C)[0]
    pay_len = struct.unpack_from("<I", hdr, 0x48)[0]
    p_crc = struct.unpack_from("<I", hdr, 0x50)[0]
    h_crc = struct.unpack_from("<I", hdr, 0xE0)[0]
    banner = hdr[0x80:0xA0].split(b"\x00", 1)[0].decode("ascii", "replace")
    calc_h = crc32_u32(hdr[0x14:0xE0])
    calc_p = crc32_u32(data[hdr_len:total_sz]) if total_sz <= len(data) and hdr_len == HEADER_SIZE else -1
    ok = magic_ok and hdr_len == HEADER_SIZE and pay_len == total_sz - HEADER_SIZE and calc_h == h_crc and calc_p == p_crc
    print(
        f"{label}: magic={'OK' if magic_ok else 'BAD'} hdr_len=0x{hdr_len:x} "
        f"total=0x{total_sz:x} banner={banner!r} "
        f"hcrc=0x{h_crc:08x}/0x{calc_h:08x} pcrc=0x{p_crc:08x}/0x{calc_p:08x} -> {'PASS' if ok else 'FAIL'}"
    )
    return ok


def build_fit(zimage_path: str, dtb_path: str, mkimage: str, out_itb: str) -> None:
    its_content = f"""/dts-v1/;

/ {{
	description = "OpenWrt Linux-6.18 FIT for ZTE ZXHN F673AV9a (1GPON)";
	#address-cells = <2>;

	images {{
		kernel@1GPON {{
			description = "OpenWrt Linux kernel for 1GPON";
			data = /incbin/("{os.path.abspath(zimage_path)}");
			type = "kernel";
			arch = "arm";
			os = "linux";
			compression = "none";
			load = <0x40008000>;
			entry = <0x40008000>;
		}};

		fdt@128s {{
			description = "Flattened Device Tree blob for 128s (F673AV9a)";
			data = /incbin/("{os.path.abspath(dtb_path)}");
			type = "flat_dt";
			arch = "arm";
			compression = "none";
			load = <0x48000000>;
			entry = <0x48000000>;
		}};
	}};

	configurations {{
		default = "conf@128s";

		conf@128s {{
			description = "Boot OpenWrt kernel with F673AV9a FDT blob";
			kernel = "kernel@1GPON";
			fdt = "fdt@128s";
		}};
	}};
}};
"""
    with tempfile.NamedTemporaryFile("w", suffix=".its", delete=False) as tf:
        tf.write(its_content)
        its_path = tf.name
    try:
        subprocess.run([mkimage, "-f", its_path, out_itb], check=True)
    finally:
        os.unlink(its_path)


def build_jffs2_marker(mkfs_jffs2: str) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        root_dir = os.path.join(td, "root")
        os.makedirs(root_dir)
        with open(os.path.join(root_dir, "openwrt-slot0"), "w") as f:
            f.write("ZTE ZXHN F673AV9a OpenWrt Slot 0\n")
        jffs_path = os.path.join(td, "marker.jffs2")
        subprocess.run(
            [
                mkfs_jffs2,
                "-l",
                "-p",
                str(ERASE_BLOCK),
                "-e",
                str(ERASE_BLOCK),
                "-s",
                "2048",
                "-n",
                "-d",
                root_dir,
                "-o",
                jffs_path,
            ],
            check=True,
        )
        data = open(jffs_path, "rb").read()
        if data[:2] != b"\x85\x19":
            raise ValueError(f"Unexpected JFFS2 magic: {data[:4].hex()}")
        if len(data) != ERASE_BLOCK:
            raise ValueError(f"Expected 1 eraseblock JFFS2 marker, got {len(data)} bytes")
        return data


def cmd_selftest(args: argparse.Namespace) -> int:
    ok = True
    for fname in ["mtd6_kernel1.bin", "mtd7_kernel2.bin"]:
        path = os.path.join(args.backup_dir, fname)
        if not os.path.exists(path):
            print(f"ERROR: {path} not found", file=sys.stderr)
            return 1
        with open(path, "rb") as f:
            data = f.read()
        ok = verify_image(data, fname) and ok

    # Also verify build_header() produces valid self-consistent CRC32s
    dummy_sz = 0x520000
    dummy_crc = 0x12345678
    hdr = build_header(dummy_sz, dummy_crc, build_date="20261221000000")
    assert len(hdr) == HEADER_SIZE
    assert b"CMCC_K419" in hdr[0x80:0xA0]
    assert struct.unpack_from("<I", hdr, 0xE0)[0] == crc32_u32(hdr[0x14:0xE0])
    assert struct.unpack_from("<I", hdr, 0x50)[0] == dummy_crc
    assert struct.unpack_from("<I", hdr, 0x58)[0] == dummy_sz
    assert struct.unpack_from("<I", hdr, 0x48)[0] == dummy_sz - HEADER_SIZE
    print("build_header() self-check: PASS")
    return 0 if ok else 1


def cmd_info(args: argparse.Namespace) -> int:
    data = open(args.image, "rb").read()
    ok = verify_image(data, args.image)
    print(f"  FIT@0x140={data[0x140:0x144].hex()}, sqfs@0x500000={data[0x500000:0x500004]!r}")
    for off in range(0, min(len(data), KERNEL_REGION_SIZE), ERASE_BLOCK):
        if data[off : off + 2] == b"\x85\x19":
            print(f"  First JFFS2 marker block: 0x{off:x}")
            break
    return 0 if ok else 1


def cmd_pack(args: argparse.Namespace) -> int:
    mkimage = args.mkimage or shutil.which("mkimage")
    mkfs_jffs2 = args.mkfs_jffs2 or shutil.which("mkfs.jffs2")
    if not mkimage:
        raise RuntimeError("mkimage not found")
    if not mkfs_jffs2:
        raise RuntimeError("mkfs.jffs2 not found")

    with tempfile.TemporaryDirectory() as td:
        itb_path = args.out_itb or os.path.join(td, "f673av9a.itb")
        build_fit(args.zimage, args.dtb, mkimage, itb_path)
        fit = open(itb_path, "rb").read()
        if fit[:4] != FIT_MAGIC:
            raise ValueError("Generated FIT missing d00dfeed magic")

    jffs_off = align_up(HEADER_SIZE + len(fit), ERASE_BLOCK)
    if jffs_off + ERASE_BLOCK > KERNEL_REGION_SIZE:
        raise ValueError(
            f"FIT too large ({len(fit)} B): jffs2 marker at 0x{jffs_off:x} exceeds 0x{KERNEL_REGION_SIZE:x}"
        )
    marker = build_jffs2_marker(mkfs_jffs2)

    rootfs = open(args.rootfs, "rb").read()
    if rootfs[:4] != SQUASHFS_MAGIC:
        raise ValueError(f"Rootfs missing SquashFS magic 'hsqs': {rootfs[:4]!r}")

    total_size = align_up(KERNEL_REGION_SIZE + len(rootfs), ERASE_BLOCK)
    if total_size > SLOT_MAX_SIZE:
        raise ValueError(f"Image size 0x{total_size:x} exceeds 32 MiB slot limit!")

    img = bytearray(b"\xFF" * total_size)
    img[HEADER_SIZE : HEADER_SIZE + len(fit)] = fit
    img[jffs_off : jffs_off + len(marker)] = marker
    img[KERNEL_REGION_SIZE : KERNEL_REGION_SIZE + len(rootfs)] = rootfs

    payload_crc = crc32_u32(img[HEADER_SIZE:total_size])
    hdr = build_header(total_size=total_size, payload_crc=payload_crc, build_date=args.build_date)
    img[:HEADER_SIZE] = hdr

    with open(args.out, "wb") as f:
        f.write(img)

    if not verify_image(bytes(img), args.out):
        return 1
    print(
        f"Packed F673AV9a Slot 0 image: FIT={len(fit)} B (0x140..0x{HEADER_SIZE+len(fit):x}), "
        f"JFFS2_marker@0x{jffs_off:x}, rootfs={len(rootfs)} B @0x{KERNEL_REGION_SIZE:x}, "
        f"total={total_size} B ({total_size / 1048576:.2f} MiB)"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_st = sub.add_parser("selftest")
    p_st.add_argument("--backup-dir", default="backup_256m")
    p_st.set_defaults(func=cmd_selftest)

    p_in = sub.add_parser("info")
    p_in.add_argument("--image", required=True)
    p_in.set_defaults(func=cmd_info)

    p_pk = sub.add_parser("pack")
    p_pk.add_argument("--zimage", required=True)
    p_pk.add_argument("--dtb", required=True)
    p_pk.add_argument("--rootfs", required=True)
    p_pk.add_argument("--out", required=True)
    p_pk.add_argument("--out-itb", default=None)
    p_pk.add_argument("--mkimage", default=None)
    p_pk.add_argument("--mkfs-jffs2", default=None)
    p_pk.add_argument("--build-date", default=None)
    p_pk.set_defaults(func=cmd_pack)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
