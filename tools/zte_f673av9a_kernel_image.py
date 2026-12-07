#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
zte_f673av9a_kernel_image.py — 按 ZTE F673AV9a 原厂格式处理 OpenWrt 内核镜像
                            产出可直接写入 kernel1 / kernel2 槽的镜像

为什么需要这一步
================
F673AV9a（ZX279128S，512 MiB RAM，256 MiB SPI NAND）的 kernel 槽不是裸 uImage，
前面套着一个 0x140 字节的 ZTE 头。原厂 kernel1 槽的实测结构：

    +0x00000   ZTE 头            0x140 字节      ← 本脚本生成
    +0x00140   0x00 填充          0x1FEC0 字节
    +0x020000  JFFS2             31.88 MiB        ← mtd12 "rootfs" 的起点
                └─ 内含 0uImage（4,296,199 B，load/entry = 0x40008000）和整棵 rootfs

头里的 k_size / k_crc 覆盖 [k_off, k_off+k_size)，原厂这一段的末尾是
0x1AA0000 —— 既包含 0x140..0x20000 的填充，也包含 JFFS2 的前 27 MiB。
也就是说，原厂把头当作"整个 kernel 段（含 rootfs 卷）的封装描述"，
不是"只描述 uImage"。脚本两种场景都支持：

    裸放   k_off = 0x140，uImage 紧跟其后        —— 给 tftp + bootm 冒烟用
    复刻   k_off = 0x140，payload 放在 0x20000   —— 配合 mkfs.jffs2 出的卷，
                                                    布局与原厂逐字节同构

字段布局与证据等级
==================
偏移相对 H，H = 0x14 + jump，原厂 jump = 0 → H = 0x14。

    字段        绝对偏移   长度   原厂值              证据
    magic       0x000     16B    99999999 44444444
                                  55555555 aaaaaaaa   实测（文件开头）
    jump        0x010      4B    0                   实测，H = 0x14
    ver         0x024     16B    "V2.2.0P1N18"        实测
    cnt         0x040      4B    1                   实测
    total       0x044      4B    0x037B3080          与 GM630 的 0x03746B30 同量级，
                                                     语义未确认，build 时按 GM630 的
                                                     经验改写为 f_total
    k_size      0x048      4B    0x01A9FEC0          实测
    k_off       0x04C      4B    0x00000140          实测
    k_crc       0x050      4B    0x723FC509          ★ CRC 验证通过
    f_off       0x054      4B    0                    实测
    f_total     0x058      4B    0x01AA0000          ★ = align16(k_off+k_size)
    f_size      0x05C      4B    0                    实测
    slot0       0x060     16B    0x01A00000 0x02000000  双槽表，槽 0
    slot1       0x070     16B    0x03A00000 0x02000000  槽 1
    prod        0x080     32B    "ZXHN CMCC UNI
                                  V2.2.0P1N18"        实测
    seg_cnt     0x0A0      4B    1                   实测
    seg[3]      0x0A4     36B    (size, off, crc)     实测，指向逻辑拼接镜像里的
                                                     附加段；单 uImage 镜像没有这些段，
                                                     build 时清零（同 GM630 做法）
    (未知)      0x0C8      4B    0x00000F01          保留原值
    (未知)      0x0DC      4B    1                   保留原值
    hcrc        0x0E0      4B    0x221C2243          ★ CRC 验证通过，
                                                     覆盖 hdr[0x14 : 0x0E0)
    ctime       0x0E4     20B    "20200922031856"    实测
    cap         0x100      4B    0x10000000          实测，= 256 MiB 整片容量
    (未知)      0x104      4B    0x0001FFFF          保留原值
    (未知)      0x110     16B    见模板              保留原值

★ 两项 = 用 work/f673.bin 逐字节验证成立的校验关系：
      crc32(buf[0x140 : 0x140+0x1A9FEC0]) == 0x723FC509
      crc32(buf[0x14  : 0x0E0])           == 0x221C2243

注意 slot0 / slot1 是独立于 dts 的第二份分区证据：
0x1A00000 / 32 MiB 与 0x3A00000 / 32 MiB，和 U-Boot 的 mtdparts 完全一致。

用法
====
    # 看原厂 dump 的头（拿 f673.bin 当基准）
    python3 zte_f673av9a_kernel_image.py dump work/f673.bin

    # 裸放：套头，uImage 紧跟 0x140，填充到 32 MiB 槽
    python3 zte_f673av9a_kernel_image.py build \\
        bin/targets/sanechips/*/*-initramfs.uImage -o f673-kernel1.bin

    # 复刻原厂：payload（jffs2 卷）放在 0x20000，中间填 0x00
    python3 zte_f673av9a_kernel_image.py build f673-rootfs.jffs2 \\
        --payload-at 0x20000 --fill 00 -o f673-kernel1.bin

    # 复刻原厂：内核 → 改名 0uImage → 自造 JFFS2 → 套头（推荐）
    python3 zte_f673av9a_kernel_image.py pack kernel.uImage -o f673-kernel1.bin

    # 按实际大小：卷不补，只按 128k 对齐
    python3 zte_f673av9a_kernel_image.py pack kernel.uImage \\
        --jffs2-pad 0 -o f673-kernel1.bin

    # 校验、抽取、导出模板
    python3 zte_f673av9a_kernel_image.py verify f673-kernel1.bin
    python3 zte_f673av9a_kernel_image.py extract f673-kernel1.bin -o kernel.uImage
    python3 zte_f673av9a_kernel_image.py template work/f673.bin -o f673-hdr.bin

pack 与 build 的分工
====================
build 只是"把现成的 payload 摆到某个偏移再套头"，它不造文件系统；pack 是
"内核改名 0uImage → 自己造 JFFS2 卷 → 套 ZTE 头"。这个差别不是风格问题：
原厂 kernel 槽里根本没有裸 uImage，U-Boot 是按文件名从 JFFS2 里取 0uImage
的，所以只有 pack 的产物能走正常引导路径，build 的裸放产物只能 tftp 后
手动 bootm 冒烟。

pack 的两种尺寸模式
==================
卷的长度由 --jffs2-pad 决定，两种模式只差这一个参数：

  按原厂（默认）   --jffs2-pad 0x1A80000
                    JFFS2 卷补到 26.50 MiB（212 × 128 KiB 擦除块），节点
                    之后全是 0xFF 擦除态。于是
                        k_size  = 0x20000 - 0x140 + 0x1A80000 = 0x1A9FEC0
                        f_total = align16(0x140 + k_size)      = 0x1AA0000
                    与 work/f673.bin 的 kernel1 头逐字段相同（这两个字段是
                    原厂 CRC 逐字节验证成立的）。U-Boot 参数改不了、要靠
                    头里的尺寸去 nand read 时，用这个。

  按实际大小       --jffs2-pad 0
                    JFFS2 卷只保留真实节点，再按 --align（默认 128k）向上
                    对齐，最多补不满一个擦除块。k_size / f_total 随内核大小
                    变化，与 flash 里的实际内容一致，也不浪费尾部几十 MB。
                    代价是头里这两个字段与原厂不同。卷体超过 26.50 MiB 时，
                    只有这个模式能过（默认模式会直接报错退出）。注意这只
                    改卷长，输出文件仍会被 --pad-to 补到 32M；要连文件长
                    度也按实际，再加 --no-pad。

--pad-to 是另一层，与 k_size 无关：它把整个输出文件补到槽大小（默认 32M，
F673 的 kernel1 / kernel2 槽都是 32 MiB），尾部铺 0xFF；--no-pad 关掉后
文件就只有 k_off + k_size 那么长，适合 tftp 传输。JFFS2 的 0x1A80000 和
槽的 32M 是两个独立尺寸，不要混为一谈。

刷写（U-Boot 里，kernel1 为例）
==============================
    nand erase 0x1A00000 0x2000000
    tftpboot 0x48000000 f673-kernel1.bin
    nand write 0x48000000 0x1A00000 0x2000000
    # 启动：nand read 0x48000000 0x1A00000 0x2000000 ; bootm 0x48000000+0x140

    写 kernel2 就把 0x1A00000 换成 0x3A00000，原厂系统留在 kernel1 当退路。
    若这块 SPI NAND 在原厂 U-Boot 里走的是 `sf` 而不是 `nand`，把命令名换掉即可。

放进 OpenWrt 构建链
==================
target/linux/sanechips/image/Makefile.f673 里：

    define Build/zte-f673av9a-hdr
        python3 $(TOPDIR)/tools/zte_f673av9a_kernel_image.py \\
            pack $@ -o $@.new --quiet
        mv $@.new $@
    endef

    KERNEL := kernel-bin | append-dtb | uImage none | zte-f673av9a-hdr

零依赖：只用标准库，Python 3.6+。
"""

import argparse
import os
import struct
import sys
import time
import zlib

# ---------------------------------------------------------------- 常量

MAGIC = bytes.fromhex('999999994444444455555555aaaaaaaa')
HDR_LEN = 0x140            # 320，头长度，也是原厂 k_off
JUMP_OFF = 0x010
UIMAGE_MAGIC = b'\x27\x05\x19\x56'
FIT_MAGIC = b'\xd0\x0d\xfe\xed'
JFFS2_MAGIC = b'\x85\x19'

# 原厂 F673AV9a kernel1 头，实测自 work/f673.bin[0:0x140]。
# build 时只改写 k_size / k_off / k_crc / f_total / total / hcrc 六项，
# 其余字段（含语义未确认的 0x44、0x8C 段表、0xC8、0xDC、0x104、0x110 区）
# 一律保留原厂值 —— 看不懂的字段不动，是最不容易破坏未知语义的做法。
TEMPLATE_HEX = (
    "999999994444444455555555aaaaaaaa00000000000000000000000000000000"
    "0000000056322e322e3050314e31380000000000000000000000000000000000"
    "0100000080307b03c0fea9014001000009c53f72000000000000aa0100000000"
    "0000a0010000000200000000000000000000a003000000020000000000000000"
    "5a58484e20434d434320554e492056322e322e3050314e313800000000000000"
    "0100000040300700400074037f139f210000ca010000aa0198cea5aa00000000"
    "0000000000000000010f00000000000000000000000000000000000001000000"
    "43221c223230323030393232303331383536000000000000ffffffffffffffff"
    "00000010ffff01000000000000000000488000100024201000200042e0000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
)

# 字段偏移，相对 H（= 0x14 + jump）
F_VER = 0x10          # -> 0x024
F_CNT = 0x2C          # -> 0x040
F_TOTAL = 0x30        # -> 0x044
F_K_SIZE = 0x34       # -> 0x048
F_K_OFF = 0x38        # -> 0x04C
F_K_CRC = 0x3C        # -> 0x050
F_F_OFF = 0x40        # -> 0x054
F_F_TOTAL = 0x44      # -> 0x058
F_F_SIZE = 0x48       # -> 0x05C
F_SLOT = 0x4C         # -> 0x060
F_PROD = 0x6C         # -> 0x080
F_SEG_CNT = 0x8C      # -> 0x0A0
F_SEG = 0x90          # -> 0x0A4
F_HCRC = 0xCC         # -> 0x0E0
F_CTIME = 0xD0        # -> 0x0E4
F_CAP = 0xEC          # -> 0x100
HCRC_SPAN = 0xCC      # hcrc 覆盖 hdr[H : H+0xCC] = hdr[0x14 : 0x0E0)

NSEG = 3
SEG_LEN = 12

SLOT0_BASE = 0x01A00000
SLOT0_SIZE = 0x02000000
SLOT1_BASE = 0x03A00000
SLOT1_SIZE = 0x02000000

UIMAGE_LOAD = 0x40008000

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
        die('内部错误：模板 %d hex != %d' % (len(TEMPLATE_HEX), HDR_LEN * 2))
    return bytearray.fromhex(TEMPLATE_HEX)


def parse_fill(s):
    s = str(s).strip().lower()
    if s in ('ff', '0xff'):
        return b'\xff'
    if s in ('00', '0x00', '0'):
        return b'\x00'
    die('错误：--fill 只接受 ff 或 00')


# ---------------------------------------------------------------- 头部解析

class Header(object):
    """原厂 0x140 字节头的读取视图。"""

    def __init__(self, buf, base=0):
        self.buf = buf
        self.base = base
        self.jump = u32(buf, base + JUMP_OFF)
        self.H = base + 0x14 + self.jump

    def at(self, rel):
        return self.H + rel

    def g(self, rel):
        return u32(self.buf, self.at(rel))

    # --- 已知强字段 ---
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

    def k_crc_calc(self, limit):
        ko, ks = self.k_off(), self.k_size()
        if ko + ks > limit:
            return None
        return crc32(self.buf[ko:ko + ks])

    # --- 文本字段 ---
    def ver(self):
        raw = self.buf[self.at(F_VER):self.at(F_VER) + 16]
        return raw.split(b'\x00')[0].decode('latin-1')

    def prod(self):
        raw = self.buf[self.at(F_PROD):self.at(F_PROD) + 32]
        return raw.split(b'\x00')[0].decode('latin-1')

    def ctime(self):
        raw = self.buf[self.at(F_CTIME):self.at(F_CTIME) + 20]
        return ''.join(chr(c) if 32 <= c < 127 else '' for c in raw)

    def slots(self):
        out = []
        for i in range(2):
            o = self.at(F_SLOT) + i * 0x10
            out.append((u32(self.buf, o), u32(self.buf, o + 4),
                        u32(self.buf, o + 8), u32(self.buf, o + 0xC)))
        return out

    def segs(self):
        out = []
        for i in range(NSEG):
            o = self.at(F_SEG) + i * SEG_LEN
            out.append((u32(self.buf, o), u32(self.buf, o + 4),
                        u32(self.buf, o + 8)))
        return out


def load_header(buf, magic_offset=None):
    if magic_offset is None:
        if buf[:16] != MAGIC:
            die('错误：文件开头不是 ZTE magic。\n'
                '  期望 %s\n  实际 %s\n'
                '  从整片 dump / 槽镜像里取片段时用 --magic-offset 指定偏移。'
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


# ---------------------------------------------------------------- JFFS2
#
# 原厂 kernel 槽里的内核不是裸 uImage 摆在固定偏移，而是 JFFS2 卷里的一个普通
# 文件，文件名 "0uImage"。实测原厂区开头就是：
#
#   @0x020000 DIRENT pino=1 ino=2 ver=0 type=8 name="0uImage"   tot=47
#   @0x020030 INODE  ino=2 ver=1 mode=0o100644 isize=4296199
#                    off=0 dsize=4096 compr=6(zlib)             tot=2744
#   @0x020AE8 INODE  ino=2 ver=2 ...  off=0x1000
#
# 整个区里没有 ino=1 的根目录 inode 节点 —— 这是 mkfs.jffs2 的默认行为，
# 根 inode 由内核 jffs2 挂载时自己建。下面照样不写根 inode。
#
# 这几个函数与项目里的 zte_jffs2_tool.py 同源（同一套 crc 与节点布局），
# 搬进来是为了让本脚本零依赖、单文件就能跑。

JFFS2_EB = 0x20000            # 擦除块 128 KiB，跟 PAGESIZE=2048/BLOCKSIZE=128k 一致
JFFS2_PAGE = 4096             # 单个数据节点上限，原厂 dsize 最大就是 4096
NT_DIRENT, NT_INODE = 0xE001, 0xE002

_JTAB = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ (0xEDB88320 if _c & 1 else 0)
    _JTAB.append(_c)


def jcrc(data):
    """JFFS2 用的 crc32（kernel crc32_le 语义：init=0、末尾不取反）。"""
    c = 0
    for x in data:
        c = (c >> 8) ^ _JTAB[(c ^ x) & 0xFF]
    return c


def jffs2_encode(chunk):
    """一个数据块编成 (compr, usercompr, data, dsize)；压不动就存原样。"""
    n = len(chunk)
    if n == 0:
        return 0, 0, b'', 0
    comp = zlib.compress(chunk, 9)
    if len(comp) < n:
        return 6, 6, comp, n
    return 0, 0, chunk, n


def emit_inode(ino, ver, mode, uid, gid, isize, at, mt, ct, doff, compr, ucompr,
               data, dsize, flags=0):
    tot = 68 + len(data)
    h = bytearray(68) + data
    struct.pack_into('<HHII', h, 0, 0x1985, NT_INODE, tot, 0)
    struct.pack_into('<III', h, 0x0C, ino, ver, mode)
    struct.pack_into('<HH', h, 0x18, uid & 0xFFFF, gid & 0xFFFF)
    struct.pack_into('<IIII', h, 0x1C, isize, at, mt, ct)
    struct.pack_into('<III', h, 0x2C, doff, len(data), dsize)
    h[0x38], h[0x39] = compr, ucompr
    struct.pack_into('<H', h, 0x3A, flags)
    struct.pack_into('<I', h, 0x08, jcrc(bytes(h[0:8])))     # hdr_crc：只盖前 8 字节
    struct.pack_into('<I', h, 0x3C, jcrc(data))              # data_crc：只盖载荷
    struct.pack_into('<I', h, 0x40, jcrc(bytes(h[0:60])))    # node_crc：盖到 flags
    return bytes(h)


def emit_dirent(pino, ver, ino, mctime, dtype, name, nul=False):
    nb = name.encode('utf-8', 'surrogateescape')
    ns = len(nb) + (1 if nul else 0)
    h = bytearray(40) + nb + (b'\0' if nul else b'')
    struct.pack_into('<HHII', h, 0, 0x1985, NT_DIRENT, 40 + ns, 0)
    struct.pack_into('<IIII', h, 0x0C, pino, ver, ino, mctime)
    h[0x1C], h[0x1D] = ns, dtype
    h[0x1E:0x20] = b'\0\0'
    struct.pack_into('<I', h, 0x08, jcrc(bytes(h[0:8])))
    struct.pack_into('<I', h, 0x20, jcrc(bytes(h[0:32])))    # node_crc：盖到 unused
    struct.pack_into('<I', h, 0x24, jcrc(nb))                # name_crc：只盖名字
    return bytes(h)


class Jffs2Writer(object):
    """按擦除块写节点，两条规则跟原厂/mkfs.jffs2 一致：
    1. 节点不跨擦除块，放不下就整块挪到下一块，剩下的留 0xFF；
    2. 文件数据按"当前块还能塞多少"切开，一个节点不超过一页（4096）。"""

    def __init__(self, eb=JFFS2_EB, page=JFFS2_PAGE):
        self.eb, self.page = eb, page
        self.cur, self.buf, self.count = 0, bytearray(), 0

    def _grow(self, upto):
        if len(self.buf) < upto:
            self.buf.extend(b'\xff' * (upto - len(self.buf)))

    def room(self):
        return self.eb - (self.cur % self.eb)

    def put(self, blob):
        if len(blob) > self.eb:
            die('内部错误：节点 %d B 超过擦除块 %d B' % (len(blob), self.eb))
        if len(blob) > self.room():
            self.cur += self.room()
        self._grow(self.cur + len(blob))
        self.buf[self.cur:self.cur + len(blob)] = blob
        self.cur = (self.cur + len(blob) + 3) & ~3
        self.count += 1

    def put_stream(self, mk, payload):
        pos, ver = 0, 1
        while True:
            room = self.room() - 68
            if room < 1:
                self.cur += self.room()
                continue
            take = min(room, self.page, len(payload) - pos)
            self.put(mk(payload[pos:pos + take], pos, ver))
            pos += take
            ver += 1
            if pos >= len(payload):
                break


def build_jffs2(files, mtime=None):
    """files: [(name, bytes)] -> (最小 JFFS2 卷, 节点数)。
    ino 从 2 起，dirent ver=0，时间戳默认取原厂 0uImage 的 1615445375。"""
    ts = 1615445375 if mtime is None else mtime
    w = Jffs2Writer()
    inos = {name: 2 + i for i, (name, _d) in enumerate(files)}

    # dirent 全部先写（原厂区开头就是 dirent，ver=0）
    for name, _data in files:
        w.put(emit_dirent(1, 0, inos[name], ts, 8, name))

    for name, data in files:
        ino, isize = inos[name], len(data)

        def mk(chunk, off, ver, _ino=ino, _isize=isize):
            compr, ucompr, cdata, dsize = jffs2_encode(chunk)
            return emit_inode(_ino, ver, 0o100644, 0, 0, _isize, ts, ts, ts,
                              off, compr, ucompr, cdata, dsize)

        w.put_stream(mk, data)
    return bytes(w.buf), w.count


# ---------------------------------------------------------------- build

def cmd_build(args):
    payload = read_file(args.input)
    if not payload:
        die('错误：输入是空文件')

    head4 = payload[:4]
    if head4 == UIMAGE_MAGIC:
        kind = 'uImage'
    elif head4 == FIT_MAGIC:
        kind = 'FIT image'
    elif payload[:2] == JFFS2_MAGIC:
        kind = 'JFFS2 卷'
    else:
        kind = '未知 (%s)' % head4.hex()
        if not args.force:
            sys.stderr.write(
                '警告：payload 开头既不是 uImage/FIT magic 也不是 JFFS2，'
                '实际 %s。\n'
                '      确实要这么做就加 --force。\n' % head4.hex())
            raise SystemExit(EXIT_USAGE)

    # 模板
    hdr = default_template()
    if args.template:
        tpl = read_file(args.template)
        if len(tpl) < HDR_LEN:
            die('错误：模板 %s 只有 %d 字节，需要至少 %d'
                % (args.template, len(tpl), HDR_LEN))
        hdr[:HDR_LEN] = tpl[:HDR_LEN]

    k_off = args.k_off
    payload_at = args.payload_at if args.payload_at is not None else k_off

    if payload_at < k_off:
        die('错误：--payload-at %s 不能小于 k_off %s' % (hx(payload_at), hx(k_off)))

    # JFFS2 卷按 erase block 对齐：原厂 k 段末尾 0x1AA0000 正好是第 213 个
    # 128KiB 块的边界（0x1AA0000 / 0x20000 = 213）。mkfs.jffs2 输出若末尾
    # 不落在块边界，这里补 0xFF 补齐 —— 补出来的字节算在 k 段内，CRC 也
    # 覆盖它们，和 flash 里的实际内容一致。
    align = parse_size(args.align) if args.align else 0
    if not align and payload[:2] == JFFS2_MAGIC:
        align = 0x20000
    plen = len(payload)
    if align:
        plen = (plen + align - 1) // align * align

    # k 段的长度 = payload 末尾 - k 段起点，中间的空档也算进去（原厂就是如此）
    k_size = payload_at - k_off + plen
    f_total = align16(k_off + k_size)

    slot_size = None if args.no_pad else parse_size(args.pad_to)
    out_len = k_off + k_size
    if slot_size is not None and out_len > slot_size:
        die('错误：内容 %s 超出槽大小 %s'
            % (human(out_len), human(slot_size)))

    # uImage 的 load/entry 检查：原厂是 0x40008000，bootm 会按头里的地址搬移，
    # 不一致不一定启动失败，但地址若压到 U-Boot 自己的缓冲区就会出事。
    # uImage 头是大端，不能用 u32()。
    if head4 == UIMAGE_MAGIC and not args.no_check_load:
        try:
            load = struct.unpack_from('>I', payload, 16)[0]
            entry = struct.unpack_from('>I', payload, 20)[0]
        except struct.error:
            load = entry = None
        if load is not None and load != UIMAGE_LOAD:
            sys.stderr.write(
                '提示：uImage load=%s entry=%s，原厂是 %s / %s。\n'
                '      bootm 会按头里的 load 搬移内核；请确认 U-Boot 的下载地址\n'
                '      不与它重叠。\n'
                % (hx(load), hx(entry), hx(UIMAGE_LOAD), hx(UIMAGE_LOAD)))

    p32(hdr, Header(hdr).at(F_K_OFF), k_off)
    p32(hdr, Header(hdr).at(F_K_SIZE), k_size)
    p32(hdr, Header(hdr).at(F_F_OFF), 0)
    p32(hdr, Header(hdr).at(F_F_SIZE), 0)
    p32(hdr, Header(hdr).at(F_F_TOTAL), f_total)
    if not args.keep_total:
        p32(hdr, Header(hdr).at(F_TOTAL), f_total)

    if not args.keep_seg:
        # 原厂 seg 表指向逻辑拼接镜像里的附加段（值在 55~58 MiB 量级，
        # 超出 32 MiB 物理槽）。单 uImage 镜像没有这些段，清零。
        p32(hdr, Header(hdr).at(F_SEG_CNT), 0)
        o = Header(hdr).at(F_SEG)
        for i in range(NSEG * SEG_LEN):
            hdr[o + i] = 0x00

    if args.ctime:
        val = time.strftime('%Y%m%d%H%M%S') if args.ctime == 'now' else args.ctime
        raw = val.encode('ascii')[:20].ljust(20, b'\x00')
        o = Header(hdr).at(F_CTIME)
        hdr[o:o + 20] = raw

    # 先铺内容，CRC 必须按最终字节算（k 段里可能含填充）
    total_needed = payload_at + plen
    fill = parse_fill(args.fill)
    if slot_size is not None:
        total_needed = max(total_needed, slot_size)
    # 整个槽先铺擦除态 0xFF：槽尾没用到的 NAND 区本来就是 0xFF。
    # --fill 只管"头之后到 payload 起点"这段空档（F673 原厂是 0x00）。
    out = bytearray(b'\xff' * total_needed)
    out[:HDR_LEN] = hdr[:HDR_LEN]
    if payload_at > k_off:
        out[k_off:payload_at] = fill * (payload_at - k_off)
    out[payload_at:payload_at + len(payload)] = payload

    ho = Header(out)
    k_crc = crc32(bytes(out[k_off:k_off + k_size]))
    p32(out, ho.at(F_K_CRC), k_crc)

    # hcrc 最后算，覆盖除自己之外的整段头
    p32(out, ho.at(F_HCRC),
        crc32(bytes(out[ho.H:ho.H + HCRC_SPAN])))

    if not args.output:
        die('错误：需要 -o 输出文件', EXIT_USAGE)
    write_file(args.output, bytes(out))

    if not args.quiet:
        print('输入        %s' % args.input)
        print('  payload   %s  [%s] @ %s' % (human(len(payload)), kind, hx(payload_at)))
        print('输出        %s' % args.output)
        print('  总长      %s' % human(len(out)))
        print()
        print('  k_off     %s' % hx(k_off))
        print('  k_size    %s  (%s)'
              % (hx(k_size), human(k_size)))
        if plen != len(payload):
            print('  块对齐    payload %s -> %s（补 0xFF 到 %s 边界）'
                  % (human(len(payload)), human(plen), hx(align)))
        print('  k_crc     %s' % hx(k_crc))
        print('  f_total   %s  (align16(%s + %s))' % (hx(f_total), hx(k_off), hx(k_size)))
        print('  total     %s%s'
              % (hx(u32(out, ho.at(F_TOTAL))),
                 '' if args.keep_total else '  (按 GM630 做法改写为 f_total)'))
        print('  seg_cnt   0%s'
              % ('' if args.keep_seg else '   (原厂 seg 表已清)'))
        print('  hcrc      %s  = crc32(hdr[%s..%s))'
              % (hx(u32(out, ho.at(F_HCRC))), hx(ho.H), hx(ho.H + HCRC_SPAN)))
        print()
        print('刷写（kernel1 槽）：')
        print('  nand erase 0x%X 0x%X' % (SLOT0_BASE, SLOT0_SIZE))
        print('  tftpboot 0x48000000 %s' % os.path.basename(args.output))
        print('  nand write 0x48000000 0x%X 0x%X' % (SLOT0_BASE, SLOT0_SIZE))
        print('  nand read 0x48000000 0x%X 0x%X ; bootm 0x48000000+0x%X'
              % (SLOT0_BASE, SLOT0_SIZE, k_off))

    return EXIT_OK


# ---------------------------------------------------------------- pack

def cmd_pack(args):
    """内核 uImage → 改名 0uImage → 打成一个 JFFS2 卷 → 套 ZTE 头。

    这一步复刻原厂 kernel 槽的真实结构：
        +0x00000   ZTE 头 0x140
        +0x00140   0x00 填充（原厂这 130,752 字节全是 0x00，不是 0xFF）
        +0x20000   JFFS2 卷，里面就一个 "0uImage"

    和 build 的区别：build 是"把现成的 payload 摆到某个偏移"，pack 是"自己造
    JFFS2 卷" —— 因为原厂槽里根本没有裸 uImage 可摆，U-Boot 是从 JFFS2 里按
    文件名取 0uImage 的。
    """
    kernel = read_file(args.input)
    if not kernel:
        die('错误：输入是空文件')

    head4 = kernel[:4]
    if head4 == UIMAGE_MAGIC:
        pass
    elif head4 == FIT_MAGIC:
        sys.stderr.write('提示：输入是 FIT，原厂 0uImage 是 uImage（legacy）。继续打包。\n')
    else:
        if not args.force:
            die('错误：%s 开头不是 uImage magic（%s）。\n'
                '      要用别的东西当 0uImage 就加 --force。'
                % (args.input, head4.hex()), EXIT_USAGE)

    if head4 == UIMAGE_MAGIC:
        try:
            load = struct.unpack_from('>I', kernel, 16)[0]
            entry = struct.unpack_from('>I', kernel, 20)[0]
        except struct.error:
            load = entry = None
        if load is not None and load != UIMAGE_LOAD and not args.no_check_load:
            sys.stderr.write(
                '提示：uImage load=%s entry=%s，原厂 0uImage 是 %s / %s。\n'
                % (hx(load), hx(entry), hx(UIMAGE_LOAD), hx(UIMAGE_LOAD)))

    files = [(args.name, kernel)]
    for spec in (args.extra or []):
        if ':' not in spec:
            die('错误：--extra 要用 名字:路径 的形式，收到 %r' % spec, EXIT_USAGE)
        nm, path = spec.split(':', 1)
        files.append((nm, read_file(path)))

    ts = None
    if getattr(args, 'jffs2_mtime', None):
        ts = int(time.time()) if args.jffs2_mtime == 'now' else int(args.jffs2_mtime)

    jimg, nodes = build_jffs2(files, mtime=ts)

    hdr = default_template()
    if args.template:
        tpl = read_file(args.template)
        if len(tpl) < HDR_LEN:
            die('错误：模板 %s 只有 %d 字节，需要至少 %d'
                % (args.template, len(tpl), HDR_LEN))
        hdr[:HDR_LEN] = tpl[:HDR_LEN]

    k_off = args.k_off
    payload_at = args.payload_at if args.payload_at is not None else 0x20000
    if payload_at < k_off:
        die('错误：--payload-at %s 不能小于 k_off %s' % (hx(payload_at), hx(k_off)))
    if payload_at == k_off:
        sys.stderr.write('提示：payload 直接贴在头后面（%s），不是原厂的 %s 布局。\n'
                         % (hx(k_off), hx(0x20000)))

    # JFFS2 区大小：原厂槽里这个卷占满 212 块（0x1A80000 = 26.50 MiB），
    # 节点只用到前面一部分，后面是没写过的一块块 0xFF。U-Boot 的 bootcmd
    # 改不动时，把卷补到原厂尺寸最保险 —— 这样 k_size / f_total 跟原厂同值，
    # 万一 U-Boot 是照头里的尺寸字段去 nand read，也能对上。
    jpad = parse_size(getattr(args, 'jffs2_pad', '0') or '0')
    if jpad and jpad < len(jimg):
        die('错误：--jffs2-pad %s 比卷内容 %s 还小'
            % (hx(jpad), human(len(jimg))), EXIT_USAGE)
    if jpad > len(jimg):
        jimg = jimg + b'\xff' * (jpad - len(jimg))

    align = parse_size(args.align) if args.align else 0
    plen = len(jimg)
    if align:
        plen = (plen + align - 1) // align * align

    k_size = payload_at - k_off + plen
    f_total = align16(k_off + k_size)

    slot_size = None if args.no_pad else parse_size(args.pad_to)
    out_len = k_off + k_size
    if slot_size is not None and out_len > slot_size:
        die('错误：内容 %s 超出槽大小 %s' % (human(out_len), human(slot_size)))

    p32(hdr, Header(hdr).at(F_K_OFF), k_off)
    p32(hdr, Header(hdr).at(F_K_SIZE), k_size)
    p32(hdr, Header(hdr).at(F_F_OFF), 0)
    p32(hdr, Header(hdr).at(F_F_SIZE), 0)
    p32(hdr, Header(hdr).at(F_F_TOTAL), f_total)
    if not args.keep_total:
        p32(hdr, Header(hdr).at(F_TOTAL), f_total)
    if not args.keep_seg:
        p32(hdr, Header(hdr).at(F_SEG_CNT), 0)
        o = Header(hdr).at(F_SEG)
        for i in range(NSEG * SEG_LEN):
            hdr[o + i] = 0x00
    if args.ctime:
        val = time.strftime('%Y%m%d%H%M%S') if args.ctime == 'now' else args.ctime
        raw = val.encode('ascii')[:20].ljust(20, b'\x00')
        o = Header(hdr).at(F_CTIME)
        hdr[o:o + 20] = raw

    fill = parse_fill(args.fill)
    total_needed = payload_at + plen
    if slot_size is not None:
        total_needed = max(total_needed, slot_size)
    # 槽尾是没用到的 NAND 区，铺擦除态 0xFF；--fill 只管头与 JFFS2 之间那段
    out = bytearray(b'\xff' * total_needed)
    out[:HDR_LEN] = hdr[:HDR_LEN]
    if payload_at > k_off:
        out[k_off:payload_at] = fill * (payload_at - k_off)
    out[payload_at:payload_at + len(jimg)] = jimg

    ho = Header(out)
    k_crc = crc32(bytes(out[k_off:k_off + k_size]))
    p32(out, ho.at(F_K_CRC), k_crc)
    p32(out, ho.at(F_HCRC), crc32(bytes(out[ho.H:ho.H + HCRC_SPAN])))

    if not args.output:
        die('错误：需要 -o 输出文件', EXIT_USAGE)
    write_file(args.output, bytes(out))

    if not args.quiet:
        print('输入内核    %s  (%s)' % (args.input, human(len(kernel))))
        print('  → 改名   %s  (%s, 原厂 uImage 头)' % (args.name, human(len(kernel))))
        print('  → JFFS2  节点 %d，%s，%d 个擦除块'
              % (nodes, human(len(jimg)), (len(jimg) + 0x1FFFF) // 0x20000))
        if plen != len(jimg):
            print('            块对齐补 0xFF 到 %s（%d 块）'
                  % (hx(plen), plen // 0x20000))
        print('  → 套头   %s @ %s，%s 段 %s'
              % (hx(k_off), hx(payload_at), hx(k_size), human(k_size)))
        print('输出        %s  (%s)' % (args.output, human(len(out))))
        print()
        print('  k_off     %s' % hx(k_off))
        print('  k_size    %s' % hx(k_size))
        print('  k_crc     %s  = crc32(k 段)' % hx(k_crc))
        print('  f_total   %s  = align16(%s + %s)' % (hx(f_total), hx(k_off), hx(k_size)))
        print('  hcrc      %s  = crc32(hdr[%s..%s))'
              % (hx(u32(out, ho.at(F_HCRC))), hx(ho.H), hx(ho.H + HCRC_SPAN)))
        print()
        print('校验：python3 %s verify %s'
              % (os.path.basename(__file__), args.output))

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
    print('k 段末尾    %s' % hx(end))

    calc = h.k_crc_calc(len(buf))
    if calc is None:
        print('k_crc       无法校验：k 段超出文件（截断输入）')
        ok = False
    else:
        st = 'OK' if calc == kc else 'MISMATCH'
        if calc != kc:
            ok = False
        print('k_crc       stored %s  calc %s  %s' % (hx(kc), hx(calc), st))

    for label, off in (('0x140 处', ko), ('0x20000 处', 0x20000)):
        if off >= len(buf):
            continue
        m = buf[off:off + 4]
        tag = ('uImage' if m == UIMAGE_MAGIC else
               ('FIT' if m == FIT_MAGIC else
                ('JFFS2' if buf[off:off + 2] == JFFS2_MAGIC else
                 '非镜像 (%s)' % m.hex())))
        print('payload %-10s %s' % (label, tag))

    ft = h.f_total()
    exp = align16(end)
    st = 'OK' if ft == exp else 'MISMATCH (期望 %s)' % hx(exp)
    if ft != exp:
        ok = False
    print('f_total     %s  %s' % (hx(ft), st))
    print('total       %s  (语义未确认，不参与判定)' % hx(h.total()))
    print('f_off/f_size %s / %s'
          % (hx(h.g(F_F_OFF)), hx(h.g(F_F_SIZE))))

    for i, (b, s, x, y) in enumerate(h.slots()):
        note = ''
        if i == 0 and s == SLOT0_SIZE:
            note = '  ← kernel1'
        if i == 1 and s == SLOT1_SIZE:
            note = '  ← kernel2'
        print('slot%d       base %s  size %s  +%s +%s%s'
              % (i, hx(b), hx(s), hx(x), hx(y), note))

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
    print('cap         %s  (%s)' % (hx(h.g(F_CAP)),
                                  human(h.g(F_CAP)) if h.g(F_CAP) else '-'))

    tail_start = max(ft, end, 0x20000)
    if tail_start < len(buf):
        tail = buf[tail_start:]
        if all(c == 0xFF for c in tail):
            print('尾部        %s 全 0xFF' % human(len(tail)))
        elif all(c == 0x00 for c in tail):
            print('尾部        %s 全 0x00' % human(len(tail)))
        else:
            np = next(i for i, c in enumerate(tail) if c not in (0x00, 0xFF))
            print('尾部        %s 在 %s 起有内容' % (human(len(tail)),
                                                hx(tail_start + np)))

    print()
    print('结论        %s' % ('全部通过' if ok else '存在问题，不要刷'))
    return EXIT_OK if ok else EXIT_BAD


# ---------------------------------------------------------------- dump

def cmd_dump(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)

    def row(name, off, val, note=''):
        print('  %-11s %-6s %-14s %s' % (name, hx(off), val, note))

    print('文件 %s  %d 字节  H=%s' % (args.input, len(buf), hx(h.H)))
    print()
    print('  %-11s %-6s %-14s %s' % ('字段', '偏移', '值', '说明'))
    print('  ' + '-' * 62)
    row('magic', h.base, h.buf[h.base:h.base + 16].hex())
    row('jump', h.base + JUMP_OFF, hx(h.jump), 'H = 0x14 + jump')
    row('ver', h.at(F_VER), repr(h.ver()))
    row('cnt', h.at(F_CNT), str(h.g(F_CNT)))
    row('total', h.at(F_TOTAL), hx(h.total()), '语义未确认，与 GM630 同量级')
    row('k_size', h.at(F_K_SIZE), hx(h.k_size()), human(h.k_size()))
    row('k_off', h.at(F_K_OFF), hx(h.k_off()))
    row('k_crc', h.at(F_K_CRC), hx(h.k_crc()), '★ CRC 实测成立')
    row('f_off', h.at(F_F_OFF), hx(h.g(F_F_OFF)))
    row('f_total', h.at(F_F_TOTAL), hx(h.f_total()), '★ = align16(k_off+k_size)')
    row('f_size', h.at(F_F_SIZE), hx(h.g(F_F_SIZE)))
    for i, (b, s, x, y) in enumerate(h.slots()):
        row('slot%d' % i, h.at(F_SLOT) + i * 0x10,
            '%s %s' % (hx(b), hx(s)), '双槽表（另证：kernel%d）' % (i + 1))
    row('prod', h.at(F_PROD), repr(h.prod()))
    row('seg_cnt', h.at(F_SEG_CNT), str(h.g(F_SEG_CNT)))
    for i, (sz, off, crc) in enumerate(h.segs()):
        row('  seg%d' % i, h.at(F_SEG) + i * SEG_LEN,
            '%s %s %s' % (hx(sz), hx(off), hx(crc)), '(size off crc)')
    row('?', h.at(0xB4 - 0x14), hx(h.g(0xB4 - 0x14)), '未知，保留原值')
    row('?', h.at(0xC8 - 0x14), hx(h.g(0xC8 - 0x14)), '未知，保留原值')
    row('?', h.at(0xDC - 0x14), hx(h.g(0xDC - 0x14)), '未知，保留原值')
    row('hcrc', h.at(F_HCRC), hx(h.hcrc_stored()),
        '★ calc %s' % hx(h.hcrc_calc()))
    row('ctime', h.at(F_CTIME), h.ctime())
    row('cap', h.at(F_CAP), hx(h.g(F_CAP)),
        ('%s' % human(h.g(F_CAP))) if h.g(F_CAP) else '')
    print()
    print('  未标 ★ 的字段语义未确认，build 时原样保留。')
    return EXIT_OK


# ---------------------------------------------------------------- extract

def cmd_extract(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)
    ko, ks = h.k_off(), h.k_size()
    if ko + ks > len(buf):
        die('错误：k 段 [%s, %s) 超出文件 %d 字节（截断输入）'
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


# ---------------------------------------------------------------- template

def cmd_template(args):
    buf = read_file(args.input)
    h = load_header(buf, args.magic_offset)
    tpl = buf[h.base:h.base + HDR_LEN]
    if not args.output:
        for i in range(0, len(tpl), 64):
            print('    "%s"' % tpl[i:i + 64].hex())
        return EXIT_OK
    write_file(args.output, tpl)
    print('已导出 %s  %d 字节头模板' % (args.output, len(tpl)))
    print('校验：hcrc calc %s  stored %s'
          % (hx(crc32(tpl[h.H - h.base:h.H - h.base + HCRC_SPAN])),
             hx(h.hcrc_stored())))
    return EXIT_OK


# ---------------------------------------------------------------- main

def main(argv):
    ap = argparse.ArgumentParser(
        prog='zte_f673av9a_kernel_image.py',
        description='按 ZTE F673AV9a 原厂格式处理 OpenWrt 内核镜像',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog='示例：\n'
               '  %(prog)s dump work/f673.bin\n'
               '  %(prog)s build kernel.uImage -o f673-kernel1.bin\n'
               '  %(prog)s build f673-rootfs.jffs2 --payload-at 0x20000 '
               '--fill 00 -o f673-kernel1.bin\n'
               '  %(prog)s verify f673-kernel1.bin\n'
               '  %(prog)s extract f673-kernel1.bin -o kernel.uImage\n')
    sub = ap.add_subparsers(dest='cmd')

    b = sub.add_parser('build', help='套原厂头，产出可写槽的镜像')
    b.add_argument('input', help='输入：OpenWrt 的 *-initramfs.uImage，或 jffs2 卷')
    b.add_argument('-o', '--output', help='输出文件')
    b.add_argument('--pad-to', default='32M', help='填充到该大小（默认 32M，槽大小）')
    b.add_argument('--no-pad', action='store_true', help='不填充到槽大小')
    b.add_argument('--k-off', default=HDR_LEN, type=lambda s: int(s, 0),
                   help='k 段起点，默认 0x140（原厂值）')
    b.add_argument('--payload-at', default=None, type=lambda s: int(s, 0),
                   help='payload 实际落点，默认 = k_off；复刻原厂填 0x20000')
    b.add_argument('--fill', default='ff', help='空档填充：ff（默认）或 00（原厂）')
    b.add_argument('--align', default=None,
                   help='payload 尾部补齐到该边界（JFFS2 默认 128k，可设 0 关闭）')
    b.add_argument('--ctime', default=None,
                   help='改写编译时间串，20B ASCII；"now" 取当前；默认保留原厂')
    b.add_argument('--template', default=None, help='用外部 0x140 字节头做模板')
    b.add_argument('--keep-seg', action='store_true', help='保留模板的 seg 表')
    b.add_argument('--keep-total', action='store_true', help='保留模板的 total 字段')
    b.add_argument('--no-check-load', action='store_true', help='不检查 uImage load 地址')
    b.add_argument('--force', action='store_true', help='payload magic 不对也继续')
    b.add_argument('--quiet', action='store_true', help='只输出错误（给 Makefile 用）')

    p = sub.add_parser('pack',
                       help='内核 → 改名 0uImage → 打成 JFFS2 → 套 ZTE 头（原厂布局）')
    p.add_argument('input', help='输入：OpenWrt 的 uImage（arch/arm/boot/uImage）')
    p.add_argument('-o', '--output', help='输出文件（直接写 kernel1/kernel2 槽）')
    p.add_argument('--name', default='0uImage',
                   help='JFFS2 里的文件名，原厂是 0uImage（默认）')
    p.add_argument('--extra', action='append', metavar='名字:路径',
                   help='额外塞进同一 JFFS2 卷的文件，可重复')
    p.add_argument('--jffs2-mtime', default=None, metavar='now|秒',
                   help='JFFS2 节点时间戳，默认沿用原厂 1615445375')
    p.add_argument('--pad-to', default='32M', help='填充到该大小（默认 32M，槽大小）')
    p.add_argument('--no-pad', action='store_true', help='不填充到槽大小')
    p.add_argument('--k-off', default=HDR_LEN, type=lambda s: int(s, 0),
                   help='k 段起点，默认 0x140（原厂值）')
    p.add_argument('--payload-at', default=None, type=lambda s: int(s, 0),
                   help='JFFS2 卷落点，默认 0x20000（原厂值）')
    p.add_argument('--fill', default='00', help='头与 JFFS2 之间空档填充：00（原厂默认）或 ff')
    p.add_argument('--jffs2-pad', default='0x1A80000',
                   help='JFFS2 区补齐到该大小（尾部 0xFF 擦除态）：默认 0x1A80000，'
                        '等于原厂 212 块 = 26.50 MiB；传 0 则只按实际内容大小')
    p.add_argument('--align', default='128k',
                   help='JFFS2 卷补齐到该边界，默认 128k（一个擦除块），设 0 关闭')
    p.add_argument('--ctime', default=None, help='改写编译时间串，"now" 取当前')
    p.add_argument('--template', default=None, help='用外部 0x140 字节头做模板')
    p.add_argument('--keep-seg', action='store_true', help='保留模板的 seg 表')
    p.add_argument('--keep-total', action='store_true', help='保留模板的 total 字段')
    p.add_argument('--no-check-load', action='store_true', help='不检查 uImage load 地址')
    p.add_argument('--force', action='store_true', help='输入不是 uImage 也继续')
    p.add_argument('--quiet', action='store_true', help='只输出错误（给 Makefile 用）')

    v = sub.add_parser('verify', help='校验头结构与两项 CRC')
    v.add_argument('input')
    v.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))

    d = sub.add_parser('dump', help='打印头内字段')
    d.add_argument('input')
    d.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))

    e = sub.add_parser('extract', help='从槽镜像里抽回 k 段')
    e.add_argument('input')
    e.add_argument('-o', '--output')
    e.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))
    e.add_argument('--quiet', action='store_true')

    t = sub.add_parser('template', help='从镜像导出 0x140 字节头模板')
    t.add_argument('input')
    t.add_argument('-o', '--output')
    t.add_argument('--magic-offset', default=None, type=lambda s: int(s, 0))

    args = ap.parse_args(argv)
    if not args.cmd:
        ap.print_help()
        return EXIT_USAGE

    return {
        'build': cmd_build,
        'pack': cmd_pack,
        'verify': cmd_verify,
        'dump': cmd_dump,
        'extract': cmd_extract,
        'template': cmd_template,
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
