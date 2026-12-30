#!/usr/bin/env python3
# plt_names.py: the names of the functions that a module's PLT stubs call, from the module dump of
# `scarletnx --dump-modules` (tools/moduledump.py keeps it in ~/.cache/scarletnx/module-dumps/<key>/).
# tools/disasm.py shows a call to a stub as "?". On 2026-10-29 the investigator could not tell what the calls in
# nn::mem::StandardAllocator::Initialize did, and so not which check failed.
#
# How: each module image has a MOD0 header (its offset at image+4) that gives the dynamic section. DT_JMPREL lists
# the PLT relocations: a GOT slot and a symbol of DT_SYMTAB, named in DT_STRTAB. A stub is
# "adrp x16, PAGE; ldr x17, [x16, #OFF]; add x16, x16, #OFF; br x17": its GOT slot is PAGE + OFF.
#
# As a module: names(dump_dir) -> {GOT slot address: symbol name}; stub_target(code, i) reads a stub.
# As a program: plt_names.py DUMP_DIR ADDR...: the name for each stub address.
import os, re, struct, sys

DT_STRTAB, DT_SYMTAB, DT_JMPREL, DT_PLTRELSZ = 5, 6, 23, 2


def modules(d):
    out = []
    for l in open(os.path.join(d, "modules.txt")):
        p = l.split()
        if p and p[0] == "module":
            out.append((p[1], int(p[2], 16), int(p[3], 16)))
    return out


def names(d):
    slots = {}
    for name, base, size in modules(d):
        path = os.path.join(d, name + ".bin")
        if not os.path.exists(path):
            continue
        img = open(path, "rb").read()
        if len(img) < 8:
            continue
        mod0 = struct.unpack_from("<I", img, 4)[0]
        if mod0 + 8 > len(img) or img[mod0:mod0 + 4] != b"MOD0":
            continue
        dyn = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
        tags, off = {}, dyn
        while off + 16 <= len(img):
            tag, val = struct.unpack_from("<qQ", img, off)
            off += 16
            if tag == 0:
                break
            tags.setdefault(tag, val)
        if DT_JMPREL not in tags or DT_SYMTAB not in tags or DT_STRTAB not in tags:
            continue
        rel, end = tags[DT_JMPREL], tags[DT_JMPREL] + tags.get(DT_PLTRELSZ, 0)
        while rel + 24 <= end and rel + 24 <= len(img):
            r_off, r_info, _ = struct.unpack_from("<QQq", img, rel)
            rel += 24
            sym = r_info >> 32
            st = tags[DT_SYMTAB] + 24 * sym
            if st + 4 > len(img):
                continue
            n = struct.unpack_from("<I", img, st)[0]
            s0 = tags[DT_STRTAB] + n
            s1 = img.find(b"\0", s0)
            slots[base + r_off] = img[s0:s1].decode("ascii", "replace")
    return slots


def stub_target(lines):
    """The GOT slot of a stub, from its first instructions as tools/disasm.py prints them, or None."""
    text = " ".join(lines)
    m = re.search(r"adrp\s+x16, 0x([0-9a-f]+).*?ldr\s+x17, \[x16, #0x([0-9a-f]+)\]", text)
    return int(m.group(1), 16) + int(m.group(2), 16) if m else None


def latest_dump():
    root = os.path.expanduser("~/.cache/scarletnx/module-dumps")
    dirs = [os.path.join(root, x) for x in os.listdir(root)] if os.path.isdir(root) else []
    return max(dirs, key=os.path.getmtime) if dirs else None


if __name__ == "__main__":
    d = sys.argv[1]
    sl = names(d)
    print("%d PLT slots named" % len(sl))
    for a in sys.argv[2:]:
        a = int(a, 16)
        print("%x %s" % (a, sl.get(a, "?")))
