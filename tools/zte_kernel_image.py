#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
zte_kernel_image.py  —  给 OpenWrt 的 initramfs uImage 套 ZTE gen-B 头
                         产出可直接写入 GM630 (ZX279128S) kernel0/kernel1 槽的镜像

为什么需要这一步
================
GM630 的 U-Boot 不是 `bootm` 一个裸 uImage，它的 kernel 槽布局是：

    0x000      ZTE gen-B 头   480 字节 (0x1E0)
    0x1E0      uImage         27 05 19 56 ...
    ...        0xFF 填充到槽尾

U-Boot 实际执行的是 `nand read 0x44000000 0x2200000 0x2000000` 然后
`bootm 0x440001E0`，也就是说它跳过前 480 字节，只认 0x1E0 处的 uImage。
头本身给 ZTE 的升级工具 / web 升级页面做校验用（header CRC + kernel CRC）。

头部布局（gen B，所有偏移相对 H = base + 0x14 + jump；GM630 jump=0 → H=0x14）
=============================================================================
    magic        16B  @ 0x000   99 99 99 99 44 44 44 44 55 55 55 55 aa aa aa aa
    jump         u32  @ 0x010   0
    ver          16B  @ 0x024   "V1.1.01.208"
    cnt          u32  @ 0x050   1
    total        u32  @ 0x054   整槽有效内容末尾（含尾部附加段）
    k_size       u32  @ 0x058   uImage 长度
    k_off        u32  @ 0x05C   0x1E0
    k_crc        u32  @ 0x060   crc32(uImage payload)
    f_off        u32  @ 0x064   0  (GM630 无独立 fs 段)
    f_total      u32  @ 0x068   align16(k_off + k_size)
    f_size       u32  @ 0x06C   0
    slot         3x u32 @ 0x070  (prev, size, next) 双槽关系表
    prod         16B  @ 0x090   "CIOT GPON UNI V1"
    seg_cnt      u32  @ 0x0D0   附加段个数
    seg          3x 12B @ 0x0D4  (size, off, crc)
    hcrc         u32  @ 0x110   crc32(头[0x14 : 0x110])   ← 覆盖 252 字节
    ctime        ASCII @ 0x114  "20201208165221"
    cap          u32  @ 0x130   0x10000000

校验关系（实测 gm630.bin 全部成立）
===================================
    k_crc  == crc32(buf[k_off : k_off + k_size])
    f_total == align16(k_off + k_size)
    hcrc   == crc32(buf[0x14 : 0x110])

用法
====
    # 单文件：加头 + 填充到 32 MiB 槽大小
    python3 zte_kernel_image.py build \\
        bin/targets/sanechips/generic/*-initramfs.uImage \\
        -o gm630-kernel1.bin

    # 只加头不填充（紧凑镜像，长度 = f_total）
    python3 zte_kernel_image.py build kernel.uImage -o k.bin --no-pad

    # 校验一个待刷写镜像
    python3 zte_kernel_image.py verify gm630-kernel1.bin

    # 打印头里所有字段
    python3 zte_kernel_image.py dump gm630-kernel1.bin

    # 从带头的镜像里抽回裸 uImage（便于 tftp 冒烟）
    python3 zte_kernel_image.py extract gm630-kernel1.bin -o kernel.uImage

刷写（U-Boot 里）
================
    nand erase 0x2200000 0x2000000
    tftp 0x44000000 gm630-kernel1.bin
    nand write 0x44000000 0x2200000 0x2000000
    reset
    # 启动：nand read 0x44000000 0x2200000 0x2000000 ; bootm 0x440001E0

放进 OpenWrt 构建链（可选）
==========================
在 target/linux/sanechips/image/Makefile 里加：

    define Build/zte-genb
        python3 $(TOPDIR)/scripts/zte_kernel_image.py build $@ -o $@.new \\
            --pad-to $(KERNEL_SIZE) --quiet
        mv $@.new $@
    endef

然后在 device 里接上：

    KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage-ramboot-gm630 | zte-genb
    KERNEL_INITRAMFS_SUFFIX := .bin

零依赖：只用标准库，Python 3.6+。
"""

import argparse
import os
import struct
import sys
import zlib

# ---------------------------------------------------------------- 常量

MAGIC = bytes.fromhex('999999994444444455555555aaaaaaaa')
HDR_LEN = 0x1E0          # 480
JUMP_OFF = 0x10
H = 0x14                 # base(0) + 0x14 + jump(0)
UIMAGE_MAGIC = b'\x27\x05\x19\x56'
FIT_MAGIC = b'\xd0\x0d\xfe\xed'

# 原厂 GM630 kernel1 槽头，480 字节，实测自 gm630.bin[0:0x1E0]。
# 保留全部原厂字段（ver / prod / slot 表 / ctime / cap / 硬件串），
# build 时只改写尺寸与 CRC 六项，其余不懂的字段一律不动 —— 这是最不容易
# 破坏未知语义的做法。
TEMPLATE_HEX = (
    "999999994444444455555555aaaaaaaa00000000000000000000000000000000"
    "0000000056312e312e30312e3230380000000000000000000000000000000000"
    "0000000000000000000000000000000001000000306b7403cbb8c501e0010000"
    "2cb662c500000000b0bac5010000000000002000000000020000200200000000"
    "0000200200000002000020040000000043494f542047504f4e20554e49205631"
    "2e312e30312e3230380000000000000000000000000000000000000000000000"
    "000000000000000000000000000000000100000040b00600f0ba6d03e9cd7e43"
    "00000200b0bac501ee12ed1f0000a601b0bac70154dda2f40000000000000000"
    "00000000000000000000000001000000a78353d3323032303132303831363532"
    "3231000000000000ffffffffffffffff00000010ffff010056312e312e30312e"
    "323038000000000047504f4e000000000000000000000000155624565a583031"
    "0330000000e0000243574657313730333238313030310000ffffffffffffffff"
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
)

# 字段偏移，全部相对 H
F_VER = 0x10
F_CNT = 0x3C
F_TOTAL = 0x40
F_K_SIZE = 0x44
F_K_OFF = 0x48
F_K_CRC = 0x4C
F_F_OFF = 0x50
F_F_TOTAL = 0x54
F_F_SIZE = 0x58
F_SLOT = 0x5C
F_PROD = 0x7C
F_SEG_CNT = 0xBC
F_SEG = 0xC0
F_HCRC = 0xFC
F_CTIME = 0x100
F_CAP = 0x11C
HCRC_SPAN = 0xFC        # hcrc 覆盖 hdr[H : H+HCRC_SPAN] = 252 字节

EXIT_OK = 0
EXIT_BAD = 1
EXIT_USAGE = 2


# ---------------------------------------------------------------- 工具

def crc32(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def u32(buf, off):
    return struct.unpack_from('<I', buf, off)[0]


def p32(buf, off, val):
    struct.pack_into('<I', buf, off, val & 0xFFFFFFFF)


def align16(n):
    return (n + 15) & ~15


def hx(v):
    return '0x%X' % v


def human(n):
    if n >= 1 << 20:
        return '%.2f MiB (%d)' % (n / 1048576.0, n)
    if n >= 1 << 10:
        return '%.2f KiB (%d)' % (n / 1024.0, n)
    return '%d B' % n


def parse_size(s):
    """'32M' / '32768k' / '33554432' -> int"""
    s = str(s).strip()
    mult = 1
    if s and s[-1] in 'kK':
        mult, s = 1024, s[:-1]
    elif s and s[-1] in 'mM':
        mult, s = 1024 * 1024, s[:-1]
    elif s and s[-1] in 'gG':
        mult, s = 1024 * 1024 * 1024, s[:-1]
    try:
        return int(s, 0) * mult
    except ValueError:
        raise SystemExit('错误：无法解析尺寸 "%s"' % s)


def die(msg, code=EXIT_BAD):
    sys.stderr.write(msg.rstrip() + '\n')
    raise SystemExit(code)


def read_file(path):
    try:
        with open(path, 'rb') as f:
            return f.read()
    except OSError as e:
        die('错误：读不了 %s：%s' % (path, e), EXIT_USAGE)


def write_file(path, data):
    try:
        with open(path, 'wb') as f:
            f.write(data)
    except OSError as e:
        die('错误：写不了 %s：%s' % (path, e), EXIT_USAGE)


def default_template():
    if len(TEMPLATE_HEX) != HDR_LEN * 2:
        die('内部错误：模板长度 %d != %d' % (len(TEMPLATE_HEX), HDR_LEN * 2))
    return bytearray.fromhex(TEMPLATE_HEX)


# ---------------------------------------------------------------- 头部解析

class Header(object):
    def __init__(self, buf, base=0):
        self.buf = buf
        self.base = base
        self.jump = u32(buf, base + JUMP_OFF)
        self.H = base + 0x14 + self.jump

    def at(self, rel):
        return self.H + rel

    def g(self, rel):
        return u32(self.buf, self.at(rel))

    def k_size(self):
        return self.g(F_K_SIZE)

    def k_off(self):
        return self.g(F_K_OFF)

    def k_crc(self):
        return self.g(F_K_CRC)

    def f_total(self):
        return self.g(F_F_TOTAL)

    def total(self):
        return self.g(F_TOTAL)

    def hcrc_stored(self):
        return self.g(F_HCRC)

    def hcrc_calc(self):
        return crc32(self.buf[self.H:self.H + HCRC_SPAN])

    def ver(self):
        return self.buf[self.at(F_VER):self.at(F_VER) + 16].split(b'\x00')[0].decode('latin-1')

    def prod(self):
        return self.buf[self.at(F_PROD):self.at(F_PROD) + 16].split(b'\x00')[0].decode('latin-1')

    def ctime(self):
        raw = self.buf[self.at(F_CTIME):self.at(F_CTIME) + 20]
        return ''.join(chr(c) if 32 <= c < 127 else '' for c in raw)

    def slots(self):
        out = []
        for i in range(2):
            o = self.at(F_SLOT) + i * 0x10
            out.append((u32(self.buf, o), u32(self.buf, o + 4), u32(self.buf, o + 8)))
        return out

    def segs(self, n=3):
        out = []
        for i in range(n):
            o = self.at(F_SEG) + i * 12
            out.append((u32(self.buf, o), u32(self.buf, o + 4), u32(self.buf, o + 8)))
        return out


def load_header(buf, magic_offset=None):
    if magic_offset is None:
        if buf[:16] != MAGIC:
            die('错误：文件开头不是 ZTE magic。\n'
                '  期望 %s\n  实际 %s\n'
                '  若这是从整片 NAND dump 里切的片段，用 --magic-offset 指定 magic 偏移。'
                % (MAGIC.hex(), buf[:16].hex()))
        base = 0
    else:
        base = magic_offset
        if buf[base:base + 16] != MAGIC:
            die('错误：偏移 %s 处不是 ZTE magic' % hx(base))
    h = Header(buf, base)
    if h.H + HCRC_SPAN + 4 > len(buf):
        die('错误：头部越界（H=%s，文件 %d 字节）' % (hx(h.H), len(buf)))
    return h


# ---------------------------------------------------------------- build

def cmd_build(args):
    payload = read_file(args.input)
    if not payload:
        die('错误：输入是空文件')

    # payload 类型提示，不阻止
    head4 = payload[:4]
    if head4 == UIMAGE_MAGIC:
        kind = 'uImage'
    elif head4 == FIT_MAGIC:
        kind = 'FIT image'
    else:
        kind = '未知 (%s)' % head4.hex()
        if not args.force:
            sys.stderr.write(
                '警告：payload 开头不是 uImage/FIT magic，实际 %s。\n'
                '      U-Boot 在 0x1E0 处直接 bootm，这个 magic 不对会启动失败。\n'
                '      确实要这么做就加 --force。\n' % head4.hex())
            raise SystemExit(EXIT_USAGE)

    hdr = default_template()
    if args.template:
        tpl = read_file(args.template)
        if len(tpl) < HDR_LEN:
            die('错误：模板 %s 只有 %d 字节，需要至少 %d'
                % (args.template, len(tpl), HDR_LEN))
        hdr[:HDR_LEN] = tpl[:HDR_LEN]

    k_off = args.k_off
    k_size = len(payload)
    if k_off != HDR_LEN:
        sys.stderr.write('警告：k_off 不是 0x1E0（%s）。U-Boot 固定从 0x1E0 起 bootm，\n'
                         '      改了以后必须用 `bootm 0x44000000+k_off` 才能启动。\n' % hx(k_off))

    # 槽容量检查
    pad_to = None if args.no_pad else parse_size(args.pad_to)
    if pad_to is not None and k_off + k_size > pad_to:
        die('错误：payload %s + 头 %s 超出槽大小 %s'
            % (human(k_size), hx(k_off), human(pad_to)))

    k_crc = crc32(payload)
    f_total = align16(k_off + k_size)
    total = args.total if args.total is not None else f_total

    p32(hdr, H + F_K_OFF, k_off)
    p32(hdr, H + F_K_SIZE, k_size)
    p32(hdr, H + F_K_CRC, k_crc)
    p32(hdr, H + F_F_OFF, 0)        # GM630 没有独立 fs 段
    p32(hdr, H + F_F_SIZE, 0)
    p32(hdr, H + F_F_TOTAL, f_total)
    p32(hdr, H + F_TOTAL, total)

    if not args.keep_seg:
        # 原厂 seg 表指向尾部 JFFS2 区，initramfs 单镜像里没有这些段，
        # 留着就是错误信息，直接清零。只清 3 组 (size,off,crc) 共 36 字节，
        # 即 0xD4..0xF7；0xF8 之后还有原厂字段（实测 0x10C 处是 1），不要碰。
        p32(hdr, H + F_SEG_CNT, 0)
        for o in range(H + F_SEG, H + F_SEG + 3 * 12):
            hdr[o] = 0x00

    if args.ctime:
        if args.ctime == 'now':
            import time
            val = time.strftime('%Y%m%d%H%M%S')
        else:
            val = args.ctime
        raw = val.encode('ascii')[:20].ljust(20, b'\x00')
        hdr[H + F_CTIME:H + F_CTIME + 20] = raw

    # header CRC 最后算，它覆盖除自己以外的整段
    p32(hdr, H + F_HCRC, crc32(hdr[H:H + HCRC_SPAN]))

    out = bytes(hdr[:HDR_LEN]) + payload
    if pad_to is not None and len(out) < pad_to:
        out += b'\xff' * (pad_to - len(out))

    if not args.output:
        die('错误：需要 -o 输出文件', EXIT_USAGE)
    write_file(args.output, out)

    if not args.quiet:
        print('输入        %s' % args.input)
        print('  payload   %s  [%s]' % (human(k_size), kind))
        print('输出        %s' % args.output)
        print('  总长      %s' % human(len(out)))
        print()
        print('  k_off     %s' % hx(k_off))
        print('  k_size    %s' % hx(k_size))
        print('  k_crc     %s' % hx(k_crc))
        print('  f_total   %s  (align16(%s + %s))'
              % (hx(f_total), hx(k_off), hx(k_size)))
        print('  total     %s' % hx(total))
        print('  seg_cnt   0%s' % ('' if not args.keep_seg else '  (保留模板值)'))
        print('  hcrc      %s' % hx(u32(hdr, H + F_HCRC)))
        if pad_to is not None:
            print('  0xFF 填充 %s' % human(pad_to - (k_off + k_size)))
        print()
        print('刷写：')
        print('  nand erase 0x2200000 0x2000000')
        print('  tftp 0x44000000 %s' % os.path.basename(args.output))
        print('  nand write 0x44000000 0x2200000 0x2000000')
        print('  bootm 0x440001E0     # = 0x44000000 + 0x1E0')

    return EXIT_OK


# ---------------------------------------------------------------- verify

def cmd_verify(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)
    ok = True

    print('文件        %s   (%d 字节)' % (args.input, len(buf)))
    print('magic       %s @ %s' % (MAGIC.hex(), hx(h.base)))
    print('jump        %s   →  H = %s' % (hx(h.jump), hx(h.H)))
    print('ver         %s' % h.ver())
    print('prod        %s' % h.prod())
    print('ctime       %s' % h.ctime())
    print()

    ko, ks, kc = h.k_off(), h.k_size(), h.k_crc()
    end = ko + ks
    print('k_off       %s' % hx(ko))
    print('k_size      %s  (%s)' % (hx(ks), human(ks)))
    print('段末尾      %s  (0x1E0 + k_size)' % hx(end))

    if end > len(buf):
        print('k_crc       无法校验：kernel 段超出文件（截断输入）')
        ok = False
    else:
        calc = crc32(buf[ko:ko + ks])
        st = 'OK' if calc == kc else 'MISMATCH'
        if calc != kc:
            ok = False
        print('k_crc       stored %s  calc %s  %s' % (hx(kc), hx(calc), st))
        m = buf[ko:ko + 4]
        print('payload     %s  %s' % (m.hex(),
              'uImage' if m == UIMAGE_MAGIC else
              ('FIT' if m == FIT_MAGIC else '非 uImage/FIT')))

    ft = h.f_total()
    exp_ft = align16(end)
    st = 'OK' if ft == exp_ft else 'MISMATCH (期望 %s)' % hx(exp_ft)
    if ft != exp_ft:
        ok = False
    print('f_total     %s  %s' % (hx(ft), st))
    print('total       %s' % hx(h.total()))
    print('f_off/f_size %s / %s' % (hx(h.g(F_F_OFF)), hx(h.g(F_F_SIZE))))

    for i, (prev, size, nxt) in enumerate(h.slots()):
        print('slot%d       prev %s  size %s  next %s' % (i, hx(prev), hx(size), hx(nxt)))

    segc = h.g(F_SEG_CNT)
    print('seg_cnt     %s' % segc)
    if segc:
        for i, (sz, off, crc) in enumerate(h.segs()):
            print('  seg%d      size %s  off %s  crc %s' % (i, hx(sz), hx(off), hx(crc)))
    print()

    hc, hk = h.hcrc_calc(), h.hcrc_stored()
    st = 'OK' if hc == hk else 'MISMATCH'
    if hc != hk:
        ok = False
    print('hcrc        stored %s  calc %s  %s' % (hx(hk), hx(hc), st))

    # 尾部填充
    tail_start = max(ft, ko + ks)
    if tail_start < len(buf):
        tail = buf[tail_start:]
        if all(c == 0xFF for c in tail):
            print('尾部        %s 全 0xFF 填充' % human(len(tail)))
        else:
            np = next((i for i, c in enumerate(tail) if c != 0xFF), -1)
            print('尾部        %s 起 %s 不是 0xFF（第一处非填充 @ %s）'
                  % (human(len(tail)), hx(tail_start), hx(tail_start + np)))

    print()
    print('结论        %s' % ('全部通过，可以刷写' if ok else '存在问题，不要刷'))
    return EXIT_OK if ok else EXIT_BAD


# ---------------------------------------------------------------- dump

def cmd_dump(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)

    def row(name, val, note=''):
        print('  %-11s %-12s %s' % (name, val, note))

    print('文件 %s  %d 字节  H=%s' % (args.input, len(buf), hx(h.H)))
    print()
    row('magic', h.buf[h.base:h.base + 16].hex())
    row('jump', hx(h.jump))
    row('ver', repr(h.ver()))
    row('cnt', h.g(F_CNT))
    row('total', hx(h.total()))
    row('k_size', hx(h.k_size()), human(h.k_size()))
    row('k_off', hx(h.k_off()))
    row('k_crc', hx(h.k_crc()))
    row('f_off', hx(h.g(F_F_OFF)))
    row('f_total', hx(h.f_total()))
    row('f_size', hx(h.g(F_F_SIZE)))
    for i, (prev, size, nxt) in enumerate(h.slots()):
        row('slot%d' % i, '%s %s %s' % (hx(prev), hx(size), hx(nxt)), '(prev size next)')
    row('prod', repr(h.prod()))
    row('seg_cnt', h.g(F_SEG_CNT))
    for i, (sz, off, crc) in enumerate(h.segs()):
        row('  seg%d' % i, '%s %s %s' % (hx(sz), hx(off), hx(crc)), '(size off crc)')
    row('hcrc', hx(h.hcrc_stored()), 'calc %s' % hx(h.hcrc_calc()))
    row('ctime', h.ctime())
    row('cap', hx(h.g(F_CAP)))
    return EXIT_OK


# ---------------------------------------------------------------- extract

def cmd_extract(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)
    ko, ks = h.k_off(), h.k_size()
    if ko + ks > len(buf):
        die('错误：kernel 段 [%s, %s) 超出文件 %d 字节（截断输入）'
            % (hx(ko), hx(ko + ks), len(buf)))
    payload = buf[ko:ko + ks]
    if not args.output:
        die('错误：需要 -o 输出文件', EXIT_USAGE)
    write_file(args.output, payload)
    if not args.quiet:
        calc = crc32(payload)
        print('已抽出 %s  %s' % (args.output, human(len(payload))))
        print('k_crc stored %s  calc %s  %s'
              % (hx(h.k_crc()), hx(calc), 'OK' if calc == h.k_crc() else 'MISMATCH'))
    return EXIT_OK


# ---------------------------------------------------------------- main

def main(argv):
    ap = argparse.ArgumentParser(
        prog='zte_kernel_image.py',
        description='给 uImage 套 ZTE gen-B 头，产出 GM630 kernel 槽镜像',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog='示例：\n'
               '  %(prog)s build kernel.uImage -o kernel1.bin\n'
               '  %(prog)s verify kernel1.bin\n'
               '  %(prog)s extract kernel1.bin -o kernel.uImage\n')
    sub = ap.add_subparsers(dest='cmd')

    b = sub.add_parser('build', help='加头并填充，产出可刷镜像')
    b.add_argument('input', help='输入 uImage（OpenWrt 的 *-initramfs.uImage）')
    b.add_argument('-o', '--output', help='输出文件')
    b.add_argument('--pad-to', default='32M', help='填充到该大小（默认 32M，GM630 槽大小）')
    b.add_argument('--no-pad', action='store_true', help='不填充，长度 = align16(0x1E0+k_size)')
    b.add_argument('--k-off', default=HDR_LEN, type=lambda s: int(s, 0),
                   help='kernel 偏移，默认 0x1E0')
    b.add_argument('--total', default=None, type=lambda s: int(s, 0),
                   help='显式指定 total 字段（默认 = f_total）')
    b.add_argument('--ctime', default=None,
                   help='改写编译时间串，20 字节 ASCII；"now" 取当前时间；默认保留原厂')
    b.add_argument('--template', default=None, help='用外部 480 字节头做模板，覆盖内置模板')
    b.add_argument('--keep-seg', action='store_true', help='保留模板里的 seg 表（默认清零）')
    b.add_argument('--force', action='store_true', help='payload 不是 uImage/FIT 也继续')
    b.add_argument('--quiet', action='store_true', help='只输出错误（给 Makefile 用）')

    v = sub.add_parser('verify', help='校验头与 CRC')
    v.add_argument('input')
    v.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0),
                   help='magic 在文件中的偏移（整片 dump 时用）')

    d = sub.add_parser('dump', help='打印头内所有字段')
    d.add_argument('input')
    d.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))

    e = sub.add_parser('extract', help='从带头的镜像里抽回裸 uImage')
    e.add_argument('input')
    e.add_argument('-o', '--output')
    e.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))
    e.add_argument('--quiet', action='store_true')

    args = ap.parse_args(argv)
    if not args.cmd:
        ap.print_help()
        return EXIT_USAGE

    return {
        'build': cmd_build,
        'verify': cmd_verify,
        'dump': cmd_dump,
        'extract': cmd_extract,
    }[args.cmd](args)


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except BrokenPipeError:
        try:
            sys.stdout.close()
        except Exception:
            pass
        sys.exit(0)
    except KeyboardInterrupt:
        sys.exit(130)
#（注：内容由AI生成）
