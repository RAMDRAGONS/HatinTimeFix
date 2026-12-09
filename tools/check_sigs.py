"""Checks game.cpp's signatures and operand offsets against a HatinTimeGame.exe on disk."""
import re, struct, sys
src = open(sys.argv[1]).read()
exe = open(sys.argv[2], 'rb').read()
pe = struct.unpack_from('<I', exe, 0x3C)[0]
nsec = struct.unpack_from('<H', exe, pe + 6)[0]
opt = struct.unpack_from('<H', exe, pe + 20)[0]
base = struct.unpack_from('<Q', exe, pe + 24 + 24)[0]
secs = []
for i in range(nsec):
    o = pe + 24 + opt + i * 40
    name = exe[o:o+8].rstrip(b'\0').decode()
    vsize, va, rawsize, rawptr = struct.unpack_from('<IIII', exe, o + 8)
    secs.append((name, va, vsize, rawptr, rawsize))
text = next(s for s in secs if s[0] == '.text')
tdata = exe[text[3]:text[3] + min(text[2], text[4])]
def va2off(va):
    for n, sva, vs, rp, rs in secs:
        if sva <= va - base < sva + rs: return rp + (va - base - sva)
def rd(va, n): o = va2off(va); return exe[o:o+n]
syms = {}
for var, name, sig in re.findall(r'sym\.(\w+) = (?:reinterpret_cast<\w+>\()?find_unique\(text, "([^"]+)",\s*"([^"]+)"', src):
    rx = re.compile(b''.join(b'.' if t.startswith('?') else re.escape(bytes([int(t, 16)])) for t in sig.split()), re.S)
    hits = [m.start() for m in rx.finditer(tdata)]
    addr = base + text[1] + hits[0] if len(hits) == 1 else None
    syms[var] = addr
    print(f'{name:30s} {len(hits)} match  {hex(addr) if addr else "-"}')
for var, fn, off, opc, ln, name in re.findall(r'sym\.(\w+) = reinterpret_cast<.+?>\(\s*rip_operand\(sym\.(\w+), (0x[0-9A-F]+), \{ ([^}]+) \}, (\d+), "([^"]+)"', src):
    f = syms[fn]; insn = f + int(off, 16); opb = bytes(int(x, 16) for x in opc.split(', '))
    ok = rd(insn, len(opb)) == opb
    disp = struct.unpack('<i', rd(insn + len(opb), 4))[0]
    print(f'{name:30s} opcode {"ok" if ok else "MISMATCH"} -> {hex(insn + int(ln) + disp)}')
lp = syms['load_package'] + 0x302
print('LoadPackage mod list call', rd(lp, 1) == b'\xe8' and hex(lp + 5 + struct.unpack('<i', rd(lp + 1, 4))[0]) == hex(syms['get_mod_list']))
