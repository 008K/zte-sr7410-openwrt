"""Strict read-only FDT/FIT gate for the SR7410 R118 RAM-boot candidate."""
import argparse
import hashlib
import json
import lzma
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
LIMIT = 0x7C0000
SOURCE_ADDRESS = 0x88000000


class Invalid(ValueError):
    pass


def need(condition, message):
    if not condition:
        raise Invalid(message)


def align4(n):
    return (n + 3) & ~3


def sha(data):
    return hashlib.sha256(data).hexdigest()


def parse_fdt(data):
    """Parse tokens independently of mkfit_lzma.parse_fit; never accept partial trees."""
    need(len(data) >= 40, 'truncated FDT header')
    magic, total, ost, ostr, ors, ver, compat, cpu, nstr, nst = struct.unpack_from('>10I', data)
    need(magic == 0xD00DFEED, 'not FDT magic')
    need(ver == 17 and compat <= 17, f'unsupported FDT version {ver}/{compat}')
    need(total == len(data), f'totalsize {total} != supplied length {len(data)}')
    need(ost >= 40 and ost % 4 == 0 and nst % 4 == 0, 'structure alignment/bounds')
    need(ors >= 40 and ors % 8 == 0 and ostr >= 40, 'reserve/string alignment/bounds')
    need(ost + nst <= total and ostr + nstr <= total, 'block outside totalsize')
    need(nst >= 12 and nstr > 0, 'empty structure or strings block')
    need(ost + nst <= ostr or ostr + nstr <= ost, 'structure/strings overlap')
    # The reservation terminator is part of the reserve map, not arbitrary padding.
    ro = ors
    while True:
        need(ro + 16 <= total, 'unterminated reservation map')
        need(not (ost < ro + 16 and ro < ost + nst), 'reserve/structure overlap')
        need(not (ostr < ro + 16 and ro < ostr + nstr), 'reserve/strings overlap')
        address, size = struct.unpack_from('>QQ', data, ro)
        ro += 16
        if address == size == 0:
            break
    strings = data[ostr:ostr + nstr]
    end = ost + nst
    o = ost
    stack = []
    nodes = set()
    props = {}
    children_started = []
    end_offset = None
    while o < end:
        token_at = o
        need(o + 4 <= end, 'truncated token')
        tok, = struct.unpack_from('>I', data, o)
        o += 4
        if tok == 1:
            e = data.find(b'\0', o, end)
            need(e >= o, f'unterminated node name at 0x{token_at:x}')
            name = data[o:e].decode('ascii')
            need('/' not in name, 'slash in node name')
            if not stack:
                need(name == '' and not nodes, 'multiple/nonempty root')
            else:
                need(name != '', 'empty non-root name')
                children_started[-1] = True
            stack.append(name)
            path = '/'.join(stack)
            need(path not in nodes, f'duplicate node {path}')
            nodes.add(path)
            children_started.append(False)
            o = align4(e + 1)
            need(o <= end, 'node alignment outside structure')
        elif tok == 2:
            need(bool(stack), f'END_NODE underflow at 0x{token_at:x}')
            stack.pop()
            children_started.pop()
        elif tok == 3:
            need(bool(stack), 'property outside node')
            need(not children_started[-1], 'property follows child node')
            need(o + 8 <= end, 'truncated property header')
            length, no = struct.unpack_from('>II', data, o)
            o += 8
            need(no < len(strings), 'property name offset outside strings')
            ne = strings.find(b'\0', no)
            need(ne > no, 'empty/unterminated property name')
            name = strings[no:ne].decode('ascii')
            need(o + length <= end, 'property data outside structure')
            key = '/'.join(stack) + ':' + name
            need(key not in props, f'duplicate property {key}')
            props[key] = data[o:o + length]
            o = align4(o + length)
            need(o <= end, 'property alignment outside structure')
        elif tok == 4:
            pass
        elif tok == 9:
            need(bool(nodes) and not stack, 'FDT_END before root closes')
            need(o == end, 'tokens/padding after FDT_END inside structure')
            end_offset = token_at
            break
        else:
            raise Invalid(f'unknown token 0x{tok:08x} at 0x{token_at:x}')
    need(end_offset is not None, 'missing FDT_END')
    return props, {'nodes': len(nodes), 'properties': len(props), 'end_offset': hex(end_offset),
                   'bytes': total, 'sha256': sha(data)}


def string(props, key):
    need(key in props, f'missing {key}')
    value = props[key]
    need(value.endswith(b'\0') and value.count(b'\0') == 1, f'not one string: {key}')
    return value[:-1].decode('ascii')


def word(props, key):
    need(key in props and len(props[key]) == 4, f'not one u32: {key}')
    return struct.unpack('>I', props[key])[0]


def check_cpio(data):
    o = 0
    count = 0
    trailer = False
    while o < len(data):
        need(o + 110 <= len(data), 'truncated cpio header')
        header = data[o:o+110]
        need(header[:6] in (b'070701', b'070702'), f'bad cpio magic at {o}')
        fields = [int(header[6+i*8:14+i*8], 16) for i in range(13)]
        size, nname, checksum = fields[6], fields[11], fields[12]
        start = o + 110
        need(nname > 0 and start + nname <= len(data), 'cpio name outside archive')
        name = data[start:start+nname]
        need(name[-1:] == b'\0', 'cpio name not NUL-terminated')
        content_at = align4(start+nname)
        need(content_at+size <= len(data), 'cpio payload outside archive')
        if header[:6] == b'070702':
            need(sum(data[content_at:content_at+size]) & 0xffffffff == checksum, 'cpio checksum mismatch')
        o = align4(content_at+size)
        count += 1
        if name == b'TRAILER!!!\0':
            need(size == 0, 'cpio trailer has data')
            trailer = True
            need(not any(data[o:]), 'nonzero bytes after cpio trailer')
            break
    need(trailer, 'missing cpio trailer')
    return count


def arm64_runtime_reservation(image, load):
    """Image header image_size includes runtime memory beyond the stored bytes."""
    need(len(image) >= 64, 'truncated ARM64 Image header')
    need(image[0x38:0x3c] == b'ARM\x64', 'bad ARM64 Image magic')
    text_offset, image_size = struct.unpack_from('<QQ', image, 8)
    need(image_size > 0, 'ARM64 legacy zero image_size has unbounded runtime reservation')
    # FIT load is the Image start, not the 2 MiB-aligned placement base.
    # text_offset is informative for that base and must not be added twice.
    need(text_offset <= load, 'ARM64 text_offset placement underflow')
    reserved = max(len(image), image_size)
    need(reserved <= 0x100000000 - load, 'ARM64 runtime reservation overflow')
    return {'text_offset': hex(text_offset), 'header_image_size': image_size,
            'placement_base': hex(load - text_offset),
            'placement_base_2m_aligned': (load - text_offset) % (2 << 20) == 0,
            'placement_policy': 'NOT VERIFIED; range check is not bootloader placement validation',
            'reserved_bytes': reserved,
            'start': hex(load), 'end': hex(load + reserved)}


def validate(data, image_path, bypass_policy='absent'):
    props, meta = parse_fdt(data)
    need(len(data) <= LIMIT, 'FIT exceeds known loader limit')
    need(string(props, '/configurations:default') == 'conf-1', 'wrong default config')
    for field, expected in [('kernel', 'kernel-1'), ('fdt', 'fdt-1'), ('ramdisk', 'ramdisk-1')]:
        need(string(props, '/configurations/conf-1:' + field) == expected, f'wrong {field} binding')
    ranges = [(SOURCE_ADDRESS, SOURCE_ADDRESS+len(data), 'FIT source')]
    images = {}
    for name, kind, compression in [('kernel-1','kernel','lzma'),('fdt-1','flat_dt','none'),('ramdisk-1','ramdisk','none')]:
        prefix = '/images/' + name + ':'
        need(string(props,prefix+'type') == kind, f'wrong type for {name}')
        need(string(props,prefix+'arch') == 'arm64', f'wrong arch for {name}')
        need(string(props,prefix+'compression') == compression, f'wrong compression for {name}')
        need(prefix+'data' in props, f'missing image data {name}')
        blob = props[prefix+'data']
        load, entry = word(props,prefix+'load'), word(props,prefix+'entry')
        need(load == entry, f'load/entry drift {name}')
        expected_load = {'kernel-1':0x80080000,'fdt-1':0x82000000,'ramdisk-1':0x84000000}[name]
        need(load == expected_load, f'load address drift {name}')
        unpacked = lzma.decompress(blob, format=lzma.FORMAT_ALONE) if name == 'kernel-1' else blob
        reserved_bytes = len(unpacked)
        images[name] = {'stored_bytes':len(blob),'load':hex(load),'entry':hex(entry),'sha256':sha(blob)}
        if name == 'kernel-1':
            expected_image = Path(image_path).read_bytes()
            need(unpacked == expected_image, 'kernel does not equal measured Image-r118')
            runtime = arm64_runtime_reservation(unpacked, load)
            reserved_bytes = runtime['reserved_bytes']
            images[name]['runtime_reservation'] = runtime
            images[name]['uncompressed_bytes'] = len(unpacked)
            images[name]['uncompressed_sha256'] = sha(unpacked)
        elif name == 'fdt-1':
            fp, fm = parse_fdt(blob)
            need(bypass_policy in ('absent', 'present'), 'invalid bypass policy')
            has_bypass = '/soc/ethernet@19000000:zte,serdes-bypass' in fp
            need(has_bypass == (bypass_policy == 'present'), 'candidate bypass policy mismatch')
            need(fp.get('/chosen:stdout-path') == b'serial0:115200n8\0', 'console path drift')
            need(fp.get('/soc/watchdog@14f09000:status') == b'disabled\0', 'watchdog policy drift')
            images[name]['strict_fdt'] = fm
        else:
            archive = lzma.decompress(blob, format=lzma.FORMAT_XZ)
            images[name]['cpio_entries'] = check_cpio(archive)
        ranges.append((load,load+reserved_bytes,name))
    for i,(start,end,name) in enumerate(ranges):
        need(end <= 0x100000000, f'address range overflow {name}')
        for start2,end2,name2 in ranges[i+1:]:
            need(end <= start2 or end2 <= start, f'load/source overlap {name}/{name2}')
    return {'ok':True,'fit':meta,'images':images,
            'ranges':[{'name':name,'start':hex(start),'end':hex(end)} for start,end,name in ranges],
            'hardware_boot':'NOT RUN; static gate does not verify board DRAM map, boot or network'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fit', required=True)
    parser.add_argument('--image', default=str(ROOT/'out/Image-r118'))
    parser.add_argument('--bypass-policy', choices=['absent','present'], default='absent')
    args = parser.parse_args()
    try:
        result = validate(Path(args.fit).read_bytes(), args.image, args.bypass_policy)
    except (Invalid, ValueError, UnicodeError, OSError, lzma.LZMAError, struct.error) as exc:
        print(json.dumps({'ok':False,'error':str(exc)},ensure_ascii=False,indent=2))
        return 1
    print(json.dumps(result,ensure_ascii=False,indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
