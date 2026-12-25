"""Checks game.cpp's signatures, operand offsets and fixed call sites against a HatinTimeGame.exe on disk.

Usage: check_sigs.py src/game.cpp path/to/HatinTimeGame.exe
Exits non-zero when anything the mod looks up is missing.
"""
import re
import struct
import sys

src = open(sys.argv[1]).read()
exe = open(sys.argv[2], 'rb').read()
pe = struct.unpack_from('<I', exe, 0x3C)[0]
nsec = struct.unpack_from('<H', exe, pe + 6)[0]
opt = struct.unpack_from('<H', exe, pe + 20)[0]
base = struct.unpack_from('<Q', exe, pe + 24 + 24)[0]
secs = []
for i in range(nsec):
    o = pe + 24 + opt + i * 40
    name = exe[o:o + 8].rstrip(b'\0').decode()
    vsize, va, rawsize, rawptr = struct.unpack_from('<IIII', exe, o + 8)
    secs.append((name, va, vsize, rawptr, rawsize))
text = next(s for s in secs if s[0] == '.text')
tdata = exe[text[3]:text[3] + min(text[2], text[4])]
failures = []
lines = []


def va2off(va):
    for _, sva, _, rp, rs in secs:
        if sva <= va - base < sva + rs:
            return rp + (va - base - sva)
    return None


def rd(va, n):
    o = va2off(va)
    return exe[o:o + n] if o is not None else b''


def rel32(insn, disp_offset, length):
    return insn + length + struct.unpack('<i', rd(insn + disp_offset, 4))[0]


def literal(s):
    """Joins adjacent C string literals."""
    return ''.join(re.findall(r'"([^"]*)"', s))


def pattern(sig):
    return re.compile(b''.join(b'.' if t.startswith('?') else re.escape(bytes([int(t, 16)])) for t in sig.split()), re.S)


def report(label, ok, detail):
    lines.append(f'{label:40s} {detail}')
    print(lines[-1])
    if not ok:
        failures.append(label)


# Only builds with screen-space reflections have what belongs to them.
reflection_block = re.search(r'// Whether to draw screen-space reflections.*?this build has no screen-space reflections', src, re.S).group(0)
reflects = [m.start() for m in pattern(literal(re.search(r'sigscan::parse\(((?:"[^"]*"\s*)+),', reflection_block).group(1))).finditer(tdata)]
if len(reflects) != 1:
    report('game reflections', not reflects, f'{len(reflects)} match')
    src = src.replace(reflection_block, '')

# Every find_unique, whether stored in sym or in a local.
addrs = {}
for target, name, sig in re.findall(r'(?:sym\.(\w+)|const uintptr_t (?:\w+ = sym\.)?\w+) = (?:reinterpret_cast<\w+>\()?find_unique\(text, "([^"]+)",\s*((?:"[^"]*"\s*)+)\)', src):
    hits = [m.start() for m in pattern(literal(sig)).finditer(tdata)]
    addr = base + text[1] + hits[0] if len(hits) == 1 else None
    addrs[name] = addr
    report(name, addr is not None, f'{len(hits)} match  {hex(addr) if addr else "-"}')

# Locals and sym fields that rip_operand calls use as their base.
bases = {'enabled': base + text[1] + reflects[0]} if len(reflects) == 1 else {}
for line in src.splitlines():
    m = re.search(r'(?:const uintptr_t (\w+)|sym\.(\w+)) = (?:sym\.\w+ = )?(?:reinterpret_cast<\w+>\()?find_unique\(text, "([^"]+)"', line)
    if m:
        bases[m.group(1) or m.group(2)] = addrs.get(m.group(3))
    m = re.search(r'const uintptr_t (\w+) = sym\.(\w+) = find_unique\(text, "([^"]+)"', line)
    if m:
        bases[m.group(1)] = bases[m.group(2)] = addrs.get(m.group(3))
bases['app_free'] = bases.get('app_free')

for fn, off, opc, ln, name in re.findall(
        r'rip_operand\((?:reinterpret_cast<uintptr_t>\()?(?:sym\.)?(\w+)\)?, (0x[0-9A-Fa-f]+), \{ ([^}]+) \}, (\d+), "([^"]+)"\)', src):
    f = bases.get(fn)
    if f is None:
        report(name, False, f'base {fn} unknown')
        continue
    insn = f + int(off, 16)
    opb = bytes(int(x, 16) for x in opc.split(', '))
    ok = rd(insn, len(opb)) == opb
    target = rel32(insn, len(opb), int(ln))
    report(name, ok, f'opcode {"ok" if ok else "MISMATCH"} -> {hex(target)}')
    if ok and re.search(r'= (?:reinterpret_cast<\w+>\()?rip_operand\(\w+, ' + off + r'.*"' + re.escape(name), src):
        m = re.search(r'const uintptr_t (\w+) = rip_operand\(.*"' + re.escape(name) + '"', src)
        if m:
            bases[m.group(1)] = target

# Operands read from a function that another operand located.
for inner, off, opc, ln, name in re.findall(
        r'rip_operand\(\s*rip_operand\(.*?"([^"]+)"\), (0x[0-9A-Fa-f]+), \{ ([^}]+) \}, (\d+), "([^"]+)"\)', src):
    m = re.search(r'^' + re.escape(inner) + r'\s+opcode ok -> (0x[0-9a-f]+)$', '\n'.join(lines), re.M)
    if m is None:
        report(name, False, f'base {inner} unresolved')
        continue
    insn = int(m.group(1), 16) + int(off, 16)
    opb = bytes(int(x, 16) for x in opc.split(', '))
    ok = rd(insn, len(opb)) == opb
    report(name, ok, f'opcode {"ok" if ok else "MISMATCH"} -> {hex(rel32(insn, len(opb), int(ln)))}')

# The two TShaderMap AddShader instantiations, matched together.
m = re.search(r'sigscan::parse\(((?:"[^"]*"\s*)+),\s*pattern\);\s*const std::vector<size_t> hits', src)
if m:
    hits = [h.start() for h in pattern(literal(m.group(1))).finditer(tdata)]
    ok = len(hits) == 2 and hits[1] - hits[0] == 0x90
    report('TShaderMap add pair', ok, ' '.join(hex(base + text[1] + h) for h in hits) or '0 matches')

# Fixed call sites: the instruction must be there and, for calls, reach the expected function.
item = bases.get('item')
if item:
    state = struct.unpack('<i', rd(item + 0x2, 4))[0]
    ok = rd(item + 0x48, 3) == b'\x41\xff\x92' and struct.unpack('<i', rd(item + 0x4B, 4))[0] == state + 8
    report('ISteamUGC::GetItemState slot', ok and state // 8 in (72, 76), f'{state // 8}' + ('' if state // 8 in (72, 76) else ' (unknown to steamcache.cpp)'))
if len(reflects) == 1:
    base_pass = bases.get('render_base_pass')
    report('size of FViewInfo', bool(base_pass) and rd(base_pass + 0x35, 3) == b'\x48\x69\xf8',
           str(struct.unpack('<I', rd(base_pass + 0x38, 4))[0]) if base_pass else 'no base pass')
merge = bases.get('merge_material_map')
if merge:
    report('vertex factory map copy call', rd(merge + 0xF1, 1) == b'\xe8', hex(rel32(merge + 0xF1, 1, 5)))
for fn, off, callee in (('load_package', 0x302, 'get_mod_list'), ('mod_info_for_object', 0x14F, 'get_mod_list')):
    f, c = bases.get(fn), bases.get(callee)
    ok = f is not None and rd(f + off, 1) == b'\xe8' and rel32(f + off, 1, 5) == c
    report(f'{fn} +0x{off:X} calls {callee}', ok, 'ok' if ok else 'MISMATCH')
shader_cache = bases.get('load_shader_cache')
if shader_cache:
    for off in (0x632, 0x692):
        ok = rd(shader_cache + off - 5, 1) == b'\xe8'
        report(f'FShaderCache load return +0x{off:X}', ok, hex(rel32(shader_cache + off - 5, 1, 5)) if ok else 'no call before it')

# objhash.cpp: the object hash tables and every instruction that addresses or masks into them.
anchor = [m.start() for m in re.finditer(re.escape(b'\x25\xff\x7f\x00\x00\x48\x8d\x1d'), tdata)]
if len(anchor) == 1:
    tva = text[1]
    name_rva = tva + anchor[0] + 12 + struct.unpack_from('<i', tdata, anchor[0] + 8)[0]
    rvas = (name_rva, name_rva + 0x8000 * 8)
    sites = []
    for outer, t in enumerate(rvas):
        for m in re.finditer(re.escape(struct.pack('<I', t)), tdata):
            q = m.start()
            if 0x48 <= tdata[q - 4] <= 0x4F and tdata[q - 3] in (0x8B, 0x89, 0x8D) and tdata[q - 2] >> 6 == 2 and tdata[q - 2] & 7 == 4:
                sites.append((tva + q - 4, 'image_disp', outer))
            elif 0x48 <= tdata[q - 3] <= 0x4F and tdata[q - 2] in (0x8B, 0x89, 0x8D) and tdata[q - 1] >> 6 == 2 and tdata[q - 1] & 7 != 4:
                sites.append((tva + q - 3, 'image_disp', outer))
        for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', tdata):
            q = m.start()
            if tva + q + 7 + struct.unpack_from('<i', tdata, q + 3)[0] == t:
                sites.append((tva + q, 'rip_disp', outer))
                if tdata[q + 7:q + 13] == b'\x41\xb8\x00\x00\x04\x00':
                    sites.append((tva + q + 7, 'size', outer))
    resets = {a - 7 for a, k, _ in sites if k == 'size'}
    accesses = [x for x in sites if x[1] == 'image_disp' or (x[1] == 'rip_disp' and x[0] not in resets)]
    masks = {}
    for a, _, _ in accesses:
        for m in re.finditer(rb'(?:\x41\x81[\xe0-\xe7]|\x81[\xe0-\xe7]|\x25)\xff\x7f\x00\x00', tdata[a - tva - 0x20:a - tva + 0x20]):
            q = a - 0x20 + m.start()
            masks.setdefault(q, (q, 'mask', min(accesses, key=lambda x: abs(x[0] - q))[2]))
    sites += masks.values()
    kinds = sorted({(k, o): sum(1 for _, k2, o2 in sites if (k2, o2) == (k, o)) for _, k, o in sites}.items())
    report('object hash sites', len(sites) == 40, f'{len(sites)} at GObjHash {hex(base + name_rva)} ' + ' '.join(f'{k}{"/outer" if o else ""}={n}' for (k, o), n in kinds))
else:
    report('object hash sites', False, f'{len(anchor)} table anchors')

print(f'\n{len(failures)} problem(s)' + (': ' + ', '.join(failures) if failures else ''))
sys.exit(1 if failures else 0)
