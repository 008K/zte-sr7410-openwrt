# -*- coding: utf-8 -*-
"""mkfit_lzma.py -- 纯 Python 重建 SR7410 FIT (LZMA 内核 + 原 fdt)
结构照抄 out/sr7410-fit-new.bin 的属性集合与顺序。
用法: python tools/mkfit_lzma.py
输出: out/sr7410-fit-lzma2.bin
"""
import os, struct, sys, lzma, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_FIT = os.path.join(ROOT, 'out', 'sr7410-fit-new.bin')
KDATA   = os.path.join(ROOT, 'out', 'k_best.lzma')
IMAGE   = os.path.join(ROOT, 'out', 'owrt-Image-r66')
OUT     = os.path.join(ROOT, 'out', 'sr7410-fit-lzma2.bin')
LIMIT   = 0x840000

FDT_MAGIC   = 0xD00DFEED
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9

def align4(n): return (n + 3) & ~3

def parse_fit(d):
    magic, tot, off_struct, off_str, off_rsv, ver, lcv, boot, size_str, size_struct = struct.unpack('>10I', d[:40])
    assert magic == FDT_MAGIC
    strs = d[off_str:off_str + size_str]
    def s(o):
        e = strs.find(b'\0', o); return strs[o:e].decode()
    o = off_struct; stack = []; out = {}
    while o < off_struct + size_struct:
        tok = struct.unpack_from('>I', d, o)[0]; o += 4
        if tok == FDT_BEGIN_NODE:
            e = d.find(b'\0', o); stack.append(d[o:e].decode()); o = align4(e + 1)
        elif tok == FDT_END_NODE: stack.pop()
        elif tok == FDT_PROP:
            ln, no = struct.unpack_from('>II', d, o); o += 8
            val = d[o:o + ln]; o = align4(o + ln)
            out['/'.join(stack) + ':' + s(no)] = val
        elif tok == FDT_END: break
    return out, tot

class FdtBuilder:
    def __init__(self):
        self.struct = bytearray()
        self.strings = bytearray()
        self.stroff = {}

    def nameoff(self, name):
        if name not in self.stroff:
            self.stroff[name] = len(self.strings)
            self.strings += name.encode() + b'\0'
        return self.stroff[name]

    def begin(self, name):
        self.struct += struct.pack('>I', FDT_BEGIN_NODE) + name.encode() + b'\0'
        self.struct += b'\0' * (align4(len(self.struct)) - len(self.struct))

    def end(self):
        self.struct += struct.pack('>I', FDT_END_NODE)

    def prop(self, name, val):
        if isinstance(val, str): val = val.encode() + b'\0'
        self.struct += struct.pack('>III', FDT_PROP, len(val), self.nameoff(name)) + val
        self.struct += b'\0' * (align4(len(self.struct)) - len(self.struct))

    def prop32(self, name, v):
        self.prop(name, struct.pack('>I', v))

    def finish(self, timestamp, description):
        # END_NODE closes the root; FDT_END separately terminates the stream.
        # Keep finish idempotent so repeated serialization does not add tokens.
        structure = self.struct + struct.pack('>I', FDT_END)
        hdr_len = 40 + 16
        total = align4(hdr_len + len(structure) + len(self.strings))
        hdr = struct.pack('>10I', FDT_MAGIC, total, hdr_len, hdr_len + len(structure),
                          40, 17, 16, 0, len(self.strings), len(structure))
        out = bytearray(hdr) + b'\0' * 16 + structure + self.strings
        out += b'\0' * (total - len(out))
        return bytes(out)

def build(kdata, fdt, ts):
    b = FdtBuilder()
    b.begin('')
    b.prop32('timestamp', ts)
    b.prop('description', 'SR7410 OpenWrt FIT LZMA')
    b.prop32('#address-cells', 1)
    b.begin('images')
    b.begin('kernel-1')
    b.prop('description', 'Linux kernel for SR7410 (lzma, lc=4 pb=2 dict=16MiB)')
    b.prop('data', kdata)
    b.prop('type', 'kernel')
    b.prop('arch', 'arm64')
    b.prop('os', 'linux')
    b.prop('compression', 'lzma')
    b.prop32('load', 0x80080000)
    b.prop32('entry', 0x80080000)
    b.end()
    b.begin('fdt-1')
    b.prop('description', 'SR7410 device tree blob')
    b.prop('data', fdt)
    b.prop('type', 'flat_dt')
    b.prop('arch', 'arm64')
    b.prop('compression', 'none')
    b.prop32('load', 0x82000000)
    b.prop32('entry', 0x82000000)
    b.end()
    b.end()
    b.begin('configurations')
    b.prop('default', 'conf-1')
    b.begin('conf-1')
    b.prop('description', 'SR7410 OpenWrt')
    b.prop('kernel', 'kernel-1')
    b.prop('fdt', 'fdt-1')
    b.end()
    b.end()
    b.end()
    return b.finish(ts, 'SR7410 OpenWrt FIT LZMA')

def main():
    kdata = open(KDATA, 'rb').read()
    src = open(SRC_FIT, 'rb').read()
    img = open(IMAGE, 'rb').read()

    props, _ = parse_fit(src)
    fdt = props['/images/fdt-1:data']
    assert len(fdt) == 14179 and fdt[:4] == b'\xd0\x0d\xfe\xed'

    dec = lzma.decompress(kdata, format=lzma.FORMAT_ALONE)
    assert dec == img, ('kernel roundtrip mismatch', len(dec), len(img))
    p = kdata[0]
    print('kdata len %d 0x%X  lc=%d lp=%d pb=%d dict=%dMiB' % (len(kdata), len(kdata), p % 9, (p // 9) % 5, p // 45, struct.unpack_from('<I', kdata, 1)[0] >> 20))

    fit = build(kdata, fdt, zlib.crc32(img) & 0xffffffff)
    open(OUT, 'wb').write(fit)
    print('FIT   len %d 0x%X  limit 0x%X  margin %d' % (len(fit), len(fit), LIMIT, LIMIT - len(fit)))
    assert len(fit) < LIMIT

    # 回读自校验
    chk, _ = parse_fit(fit)
    assert chk['/images/kernel-1:data'] == kdata
    assert chk['/images/fdt-1:data'] == fdt
    assert lzma.decompress(chk['/images/kernel-1:data'], format=lzma.FORMAT_ALONE) == img
    print('verify OK: kernel-1 data %d, fdt-1 data %d, roundtrip OK' % (len(kdata), len(fdt)))

if __name__ == '__main__':
    main()
