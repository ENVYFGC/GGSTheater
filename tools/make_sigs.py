import mmap, sys, capstone
from capstone import x86_const as X
f = open(sys.argv[1], 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); md.detail = True
CODE_LO, CODE_HI = 0x1000, 0x3600000

def pattern_at(addr, nbytes):
    out = []
    for i in md.disasm(m[addr:addr + nbytes + 16], addr):
        b = list(m[i.address:i.address + i.size])
        mask = [True] * i.size
        if i.mnemonic in ('call', 'jmp') and i.size == 5 and b[0] in (0xE8, 0xE9):
            for k in range(1, 5): mask[k] = False
        elif i.mnemonic.startswith('j') and i.size == 6 and b[0] == 0x0F:
            for k in range(2, 6): mask[k] = False
        else:
            for op in i.operands:
                if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                    off = i.disp_offset
                    for k in range(off, off + 4): mask[k] = False
        out += [(v if keep else None) for v, keep in zip(b, mask)]
        if len(out) >= nbytes: break
    return out

def count(pat):
    first = next(i for i, v in enumerate(pat) if v is not None)
    anchor = bytes([v for v in pat[first:first + 1]])
    n, at, hits = 0, CODE_LO, []
    while True:
        at = m.find(anchor, at, CODE_HI)
        if at < 0: break
        s = at - first
        if all(v is None or m[s + k] == v for k, v in enumerate(pat)):
            hits.append(s)
            if len(hits) > 1: break
        at += 1
    return hits

def sig(addr):
    for n in range(16, 96, 8):
        p = pattern_at(addr, n)
        h = count(p)
        if h == [addr]:
            return ' '.join('??' if v is None else '%02X' % v for v in p)
    return None

targets = dict(
    AllocReplayLoadBuffer=0x1159810, ReplaySetupStartPlaying=0xbcdf00, SetBattleCPU=0x110dae0,
    SceneRequestCtor=0xb4e5d0, SubmitSceneRequest=0x110d8e0,
    GameCommonRef=0x127e04b, ReplayLoadBufferRef=0x1159814, GWorldRef=0,
)
for name, a in targets.items():
    if a == 0: continue
    s = sig(a)
    print(f'{name} rva={a:#x}: {s}')
