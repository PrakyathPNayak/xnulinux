#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Links an x86_64 kernel collection (an MH_FILESET) for xnu.ko's x86_64 port: the hosted kernel where it is linked,
the kernel's pseudo-extensions (com.apple.kpi.*) and kexts linked from x86_64 object files (scripts/kclink/kextld.py).

    kclink_x86.py KERNEL XNU_SOURCE OUTPUT [--native SPEC.json...]

A native kext's spec is kclink.py's (name, bundle, version, objects, start, stop, libraries, personalities, plist); its
symbols, as linked, are written to OUTPUT with suffix .natives.json.

The arm64 collection (kclink.py) is laid out like a macOS kernelcache, the kernel's segments in the collection's. The
x86_64 kernel is a static image with __HIB below its __TEXT, and xnu.ko places it unslid, so here it stays as linked,
whole: the collection's header goes below its lowest segment, the kernel's bytes are one segment of the collection
(__KERNEL), and what kexts bring goes after the kernel's end. On x86_64 XNU applies a collection's chained fixups
itself (i386_slide_and_rebase_image, DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE); the kernel has none (its pointers are
addresses, and it is not slid), so its local relocations are left out.

Top-level segments, in this order (the chained fixups' segment indexes): __TEXT (the collection's header),
__KERNEL, __PRELINK_TEXT, __TEXT_EXEC, __DATA_CONST, __DATA (kexts), __PRELINK_INFO, __LINKEDIT (the kernel's symbols
and the chained fixups)."""
import argparse
import hashlib
import json
import plistlib
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from macho import (HEADER, LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_UNIXTHREAD, LC_UUID, LC_SEGMENT_SPLIT_INFO,  # noqa
                   LC_FUNCTION_STARTS, LC_DATA_IN_CODE, LC_DYLD_CHAINED_FIXUPS, LC_FILESET_ENTRY, MH_FILESET, MH_EXECUTE,
                   MH_MAGIC_64, CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL, NLIST, PTR_X86_64_KERNEL_CACHE, X86_KC_PAGE,
                   Image, Segment, Section, align, kc_write_fixups)
from kclink import prelink_xml  # noqa: E402
import kextld  # noqa: E402

KERNEL_ID = 'com.apple.kernel'
MH_DYLIB_IN_CACHE = 0x80000000
LC_BUILD_VERSION = 0x32
HEADER_SIZE = 0x4000            # the collection's header and load commands, below the kernel's lowest segment
NO_ADDRESS = 0x7fffffffffffffff  # a codeless kext's _PrelinkExecutableLoadAddr
# what the kernel's header keeps: its link-edit data other than the symbols (split info, function starts) stays out
KERNEL_DROPPED_CMDS = {LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_DATA_IN_CODE, 0x1d}   # 0x1d: LC_CODE_SIGNATURE
KEXT_REGIONS = ['__PRELINK_TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA']
PROT = {'__TEXT': 1, '__KERNEL': 7, '__PRELINK_TEXT': 1, '__TEXT_EXEC': 5, '__DATA_CONST': 3, '__DATA': 3,
        '__PRELINK_INFO': 3, '__LINKEDIT': 1}
KPI = {'BSDKernel': 'com.apple.kpi.bsd', 'MACFramework': 'com.apple.kpi.dsep', 'IOKit': 'com.apple.kpi.iokit',
       'Libkern': 'com.apple.kpi.libkern', 'Mach': 'com.apple.kpi.mach', 'Private': 'com.apple.kpi.private',
       'Unsupported': 'com.apple.kpi.unsupported'}


def fail(msg):
    sys.exit(f'kclink_x86: {msg}')


def kpi_entries(xnu, version):
    """The kernel's pseudo-extensions, from XNU's own config/System.kext/PlugIns, as a kernelcache lists them."""
    entries = []
    for bundle, ident in KPI.items():
        text = (xnu / 'config/System.kext/PlugIns' / f'{bundle}.kext/Info.plist').read_text()
        text = text.replace('###KERNEL_VERSION_LONG###', version)
        text = text.replace('###KERNEL_VERSION_SHORT###', '.'.join(version.split('.')[:2]))
        entry = plistlib.loads(text.encode())
        if entry['CFBundleIdentifier'] != ident or not entry.get('OSKernelResource'):
            fail(f'{bundle}.kext: not the kernel resource {ident}')
        entry.update({'_PrelinkBundlePath': f'/System/Library/Extensions/System.kext/PlugIns/{bundle}.kext',
                      '_PrelinkExecutableLoadAddr': NO_ADDRESS, '_PrelinkExecutableSourceAddr': NO_ADDRESS})
        entries.append(entry)
    return entries


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('kernel')
    ap.add_argument('xnu', type=Path, help='the XNU source tree the kernel was built from')
    ap.add_argument('output')
    ap.add_argument('--native', nargs='+', action='extend', default=[])
    args = ap.parse_args()

    kbuf = open(args.kernel, 'rb').read()
    kernel = Image(kbuf)
    if kernel.cputype != CPU_TYPE_X86_64 or kernel.filetype != MH_EXECUTE:
        fail(f'{args.kernel}: not an x86_64 kernel')
    m = re.search(rb'Darwin Kernel Version ([0-9.]+):', kbuf)
    if not m:
        fail(f'{args.kernel}: no version string')
    version = m.group(1).decode()
    ktext = kernel.segment('__TEXT')
    if ktext is None or ktext.fileoff != 0 or kernel.segments[0] is not ktext:
        fail('the kernel\'s first segment is not its __TEXT with the header (XNU takes the first one to be it)')
    ksegs = [s for s in kernel.segments if s.name != '__LINKEDIT' and s.vmsize]
    klow = min(s.vmaddr for s in ksegs)
    kend = max(s.vmaddr + s.vmsize for s in ksegs)
    hdr = klow - HEADER_SIZE
    if klow & (X86_KC_PAGE - 1) or kend & (X86_KC_PAGE - 1):
        fail('the kernel\'s segments are not page-aligned')

    # the kernel's bytes where it is linked
    out = bytearray(kend - hdr)
    for s in ksegs:
        if s.filesize:
            out[s.vmaddr - hdr:s.vmaddr - hdr + s.filesize] = kbuf[s.fileoff:s.fileoff + s.filesize]
    regions = {'__TEXT': (0, HEADER_SIZE), '__KERNEL': (klow - hdr, kend - klow)}

    # native kexts: laid out region by region after the kernel (each kext's __TEXT in __PRELINK_TEXT, its code in
    # __TEXT_EXEC...), then linked against the kernel and each other
    specs = []
    for path in args.native:
        spec = json.loads(Path(path).read_text())
        if spec['bundle'] in (sp['bundle'] for sp, _ in specs):
            fail(f'{path}: {spec["bundle"]} is in the collection already')
        try:
            specs.append((spec, kextld.Kext(spec, json.loads(Path(spec['objects']).read_text()), 'x86_64')))
        except kextld.LinkError as e:
            fail(f'{spec["bundle"]}: {e}')
    sizes = []
    for spec, kx in specs:
        try:
            sizes.append(kx.layout())
        except kextld.LinkError as e:
            fail(f'{spec["bundle"]}: {e}')
    addrs = [{} for _ in specs]
    for region, seg in zip(KEXT_REGIONS, kextld.SEGMENTS):
        start = pos = align(len(out), X86_KC_PAGE)
        for i, sz in enumerate(sizes):
            if seg in sz:
                size, al = sz[seg]
                pos = align(pos, max(al, X86_KC_PAGE))    # a page each: XNU sets each segment's protections
                addrs[i][seg] = hdr + pos
                pos += size
        end = align(pos, X86_KC_PAGE)
        out += b'\0' * (end - len(out))
        regions[region] = (start, end - start)
    for (spec, kx), a in zip(specs, addrs):
        kx.place(a, hdr)
    ksyms, kexports = {}, {}
    for n, t, sc, d, v in kernel.symbols():
        if not t & 0xe0 and (t & 0x0e) == 0x0e:     # N_STAB, N_TYPE == N_SECT
            if t & 1:                               # N_EXT
                kexports[n] = ksyms[n] = v
            else:
                ksyms.setdefault(n, v)
    native_exports = {}
    for spec, kx in specs:
        for name, where in kx.globals.items():
            native_exports.setdefault(name, kx.addr_of(where))

    def resolve(name):
        for table in (native_exports, kexports, ksyms):     # ksyms: the kernel's private symbols too
            if name in table:
                return table[name]
        return None

    fixups, natives, linked = {}, {}, []
    for spec, kx in specs:
        try:
            r = kx.link(resolve)
        except kextld.LinkError as e:
            fail(str(e))
        for va, f in r['fixups'].items():
            fixups[va - hdr] = f
        natives.update(r['symbols'])
        linked.append((spec, kx, r))
        print(f'{spec["bundle"]}: linked, header at {kx.segs["__TEXT"]["addr"]:#x}, {len(r["fixups"])} pointers')

    # the prelink info: the pseudo-extensions and the native kexts
    entries = kpi_entries(args.xnu, version)
    for spec, kx, r in linked:
        entries.append(kx.plist(kx.out[('__DATA', '__data')].addr))
    kuuid = kernel.cmd(LC_UUID)
    kcid = hashlib.sha256(b'xnulinux x86_64 kernel collection' + (kuuid or b'') +
                          b''.join(spec['bundle'].encode() for spec, kx, r in linked)).digest()[:16]
    info = {'_PrelinkInfoDictionary': entries, '_PrelinkKCID': kcid, 'OSPrelinkInfoContainsUUIDs': True}
    plist = prelink_xml(info)
    pi_off = align(len(out), X86_KC_PAGE)
    out += b'\0' * (pi_off - len(out))
    out += plist
    out += b'\0' * (align(len(out), X86_KC_PAGE) - len(out))
    regions['__PRELINK_INFO'] = (pi_off, len(out) - pi_off)

    # the native kexts' bytes, before the chained fixups are written into them
    for spec, kx, r in linked:
        for seg, b in r['segments'].items():
            off = kx.segs[seg]['addr'] - hdr
            out[off:off + len(b)] = b

    # __LINKEDIT: the kernel's symbols, then the chained fixups
    le_off = len(out)
    symoff, nsyms, stroff, strsize = kernel.symtab
    k_symoff = len(out)
    out += kbuf[symoff:symoff + NLIST.size * nsyms]
    k_stroff = len(out)
    out += kbuf[stroff:stroff + strsize]
    out += b'\0' * (align(len(out), 8) - len(out))
    order = ['__TEXT', '__KERNEL'] + KEXT_REGIONS + ['__PRELINK_INFO', '__LINKEDIT']
    top = [(n, regions[n][0], regions[n][1]) if n != '__LINKEDIT' else (n, le_off, 0) for n in order]
    try:
        blob = kc_write_fixups(out, hdr, top, fixups, fmt=PTR_X86_64_KERNEL_CACHE, page=X86_KC_PAGE)
    except ValueError as e:
        fail(str(e))
    fix_off = len(out)
    out += blob
    out += b'\0' * (align(len(out), X86_KC_PAGE) - len(out))
    regions['__LINKEDIT'] = (le_off, len(out) - le_off)

    # the native kexts' headers (their symbol tables: empty, in the collection's __LINKEDIT)
    for spec, kx, r in linked:
        h = kx.header((hdr + le_off, le_off, len(out) - le_off))
        off = kx.segs['__TEXT']['addr'] - hdr
        out[off:off + len(h)] = h

    # the kernel's header: in the collection (MH_DYLIB_IN_CACHE), its segments at their file offsets in it, its
    # symbols where they went, its local relocations left out (it is placed where it is linked)
    cmds = []
    for cmd, raw in kernel.cmds:
        if cmd in KERNEL_DROPPED_CMDS:
            continue
        if cmd == LC_SEGMENT_64:
            seg = Segment(raw)
            if seg.name == '__LINKEDIT':
                seg.vmaddr, seg.fileoff = hdr + le_off, le_off
                seg.vmsize = seg.filesize = len(out) - le_off
            else:
                seg.fileoff = seg.vmaddr - hdr if seg.vmsize else 0
                for sec in seg.sections:
                    sec.offset = 0 if sec.zerofill else sec.addr - hdr
            raw = seg.pack()
        elif cmd == LC_SYMTAB:
            raw = struct.pack('<IIIIII', LC_SYMTAB, 24, k_symoff, nsyms, k_stroff, strsize)
        elif cmd == LC_DYSYMTAB:
            f = list(struct.unpack_from('<18I', raw, 8))
            if any(f[i] for i in (7, 9, 11, 13, 15)):      # ntoc, nmodtab, nextrefsyms, nindirect, nextrel
                fail('the kernel has tables of its LC_DYSYMTAB besides symbols and local relocations')
            f[16] = f[17] = 0                               # locreloff, nlocrel: not slid, nothing to relocate
            raw = struct.pack('<II18I', LC_DYSYMTAB, 80, *f)
        cmds.append(raw)
    body = b''.join(cmds)
    magic, cpu, sub, ft, _, old_size, flags, res = HEADER.unpack_from(kbuf, 0)
    koff = ktext.vmaddr - hdr
    out[koff:koff + HEADER.size + old_size] = HEADER.pack(magic, cpu, sub, ft, len(cmds), len(body),
                                                          flags | MH_DYLIB_IN_CACHE, res) + body + \
        b'\0' * (old_size - len(body))

    # the collection's header
    tcmds = [struct.pack('<II', LC_UUID, 24) + hashlib.sha256(kcid).digest()[:16]]
    bv = kernel.cmd(LC_BUILD_VERSION)
    if bv:
        tcmds.append(bv)
    tcmds.append(kernel.cmd(LC_UNIXTHREAD))
    tcmds.append(struct.pack('<IIII', LC_DYLD_CHAINED_FIXUPS, 16, fix_off, len(blob)))
    for n in order:
        a, size = regions[n]
        s = Segment(name=n, vmaddr=hdr + a, vmsize=size, fileoff=a, filesize=size, prot=PROT[n])
        if n == '__PRELINK_INFO':
            sec = Section(b'\0' * 80)
            sec.sectname, sec.segname, sec.addr, sec.size, sec.offset = '__info', n, hdr + a, len(plist), a
            s.sections.append(sec)
        tcmds.append(s.pack())
    for name, va in [(KERNEL_ID, ktext.vmaddr)] + [(spec['bundle'], kx.segs['__TEXT']['addr']) for spec, kx, r in linked]:
        nm = name.encode() + b'\0'
        size = align(32 + len(nm), 8)
        tcmds.append(struct.pack('<IIQQII', LC_FILESET_ENTRY, size, va, va - hdr, 32, 0) + nm.ljust(size - 32, b'\0'))
    tbody = b''.join(tcmds)
    if HEADER.size + len(tbody) > HEADER_SIZE:
        fail(f'the collection\'s load commands ({len(tbody):#x} bytes) do not fit in its header')
    out[0:HEADER_SIZE] = (HEADER.pack(MH_MAGIC_64, CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL, MH_FILESET, len(tcmds),
                                      len(tbody), 0, 0) + tbody).ljust(HEADER_SIZE, b'\0')

    Path(args.output).write_bytes(out)
    Path(args.output).with_suffix('.natives.json').write_text(json.dumps(natives))
    print(f'wrote {args.output}: {len(out):#x} bytes, header at {hdr:#x}, kernel {klow:#x}-{kend:#x}, '
          f'{len(entries) - len(linked)} pseudo-extensions, {len(linked)} kexts, {len(fixups)} chained pointers')


if __name__ == '__main__':
    main()
