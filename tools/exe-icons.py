#!/usr/bin/env python3
"""Puts icons into a finished Windows program, next to the resources it already has.
Usage: exe-icons.py PROGRAM.exe ID=FILE.ico...    Explorer shows the lowest ID. Run it before signing."""
import struct, sys

ICON, GROUP, LANG = 3, 14, 1033


def u16(b, at): return struct.unpack_from("<H", b, at)[0]
def u32(b, at): return struct.unpack_from("<I", b, at)[0]
def up(n, to): return (n + to - 1) // to * to


def read_tree(rs, at, base):
    """A resource directory as {key: subtree or (data, codepage)}. Named keys are str, numbered ones int."""
    out = {}
    for i in range(u16(rs, at + 12) + u16(rs, at + 14)):
        key, to = struct.unpack_from("<II", rs, at + 16 + i * 8)
        if key >> 31:
            n = key & 0x7FFFFFFF
            key = rs[n + 2:n + 2 + u16(rs, n) * 2].decode("utf-16-le")
        if to >> 31:
            out[key] = read_tree(rs, to & 0x7FFFFFFF, base)
        else:
            rva, size, page = struct.unpack_from("<III", rs, to)
            out[key] = (rs[rva - base:rva - base + size], page)
    return out


def write_tree(tree, base):
    dirs, todo = [], [tree]
    while todo:  # breadth first, as the linkers do
        d = todo.pop(0)
        dirs.append(d)
        todo += [d[k] for k in order(d) if isinstance(d[k], dict)]
    where, at = {}, 0
    for d in dirs:
        where[id(d)] = at
        at += 16 + 8 * len(d)
    leaves = [(d, k) for d in dirs for k in order(d) if not isinstance(d[k], dict)]
    entry = {(id(d), k): at + 16 * i for i, (d, k) in enumerate(leaves)}
    at += 16 * len(leaves)
    names, text = {}, b""
    for d in dirs:
        for k in d:
            if isinstance(k, str) and k not in names:
                names[k] = at + len(text)
                text += struct.pack("<H", len(k)) + k.encode("utf-16-le")
    at = up(at + len(text), 8)
    data, entries = b"", b""
    for d, k in leaves:
        blob, page = d[k]
        entries += struct.pack("<IIII", base + at + len(data), len(blob), page, 0)
        data += blob.ljust(up(len(blob), 8), b"\0")
    out = b""
    for d in dirs:
        named = sum(isinstance(k, str) for k in d)
        out += struct.pack("<IIHHHH", 0, 0, 0, 0, named, len(d) - named)
        for k in order(d):
            to = where[id(d[k])] | 1 << 31 if isinstance(d[k], dict) else entry[(id(d), k)]
            out += struct.pack("<II", names[k] | 1 << 31 if isinstance(k, str) else k, to)
    return (out + entries + text).ljust(at, b"\0") + data


def order(d): return sorted(d, key=lambda k: (isinstance(k, int), k))


def main(path, icons):
    exe = bytearray(open(path, "rb").read())
    pe = u32(exe, 0x3C)
    assert exe[pe:pe + 4] == b"PE\0\0"
    opt = pe + 24
    assert u16(exe, opt) == 0x20B, "64-bit programs only"
    assert u32(exe, opt + 112 + 4 * 8) == 0, "already signed"
    count, table = u16(exe, pe + 6), opt + u16(exe, pe + 20)
    align, file_align = u32(exe, opt + 32), u32(exe, opt + 36)
    sections = [struct.unpack_from("<8sIIII", exe, table + i * 40) for i in range(count)]
    tree, old = {}, u32(exe, opt + 112 + 2 * 8)
    for _, vsize, rva, raw, at in sections:
        if old and rva <= old < rva + max(vsize, raw):
            assert old == rva, "resources must start their section"
            tree = read_tree(bytes(exe[at:at + raw]), 0, rva)
    tree[ICON], tree[GROUP] = {}, {}
    for spec in icons:
        number, file = spec.split("=", 1)
        ico = open(file, "rb").read()
        n = u16(ico, 4)
        group = ico[:6]
        for i in range(n):
            head, size, at = ico[6 + i * 16:14 + i * 16], *struct.unpack_from("<II", ico, 14 + i * 16)
            image = len(tree[ICON]) + 1
            tree[ICON][image] = {LANG: (ico[at:at + size], 0)}
            group += head + struct.pack("<IH", size, image)
        tree[GROUP][int(number)] = {LANG: (group, 0)}
    end = max(rva + max(vsize, raw) for _, vsize, rva, raw, _ in sections)
    base, header = up(end, align), table + count * 40
    assert header + 40 <= u32(exe, opt + 60) and not any(exe[header:header + 40]), "no room for a section header"
    body = write_tree(tree, base)
    exe += b"\0" * (up(len(exe), file_align) - len(exe))
    raw = up(len(body), file_align)
    struct.pack_into("<8sIIIIIIHHI", exe, header, b".icons", len(body), base, raw, len(exe), 0, 0, 0, 0, 0x40000040)
    exe += body.ljust(raw, b"\0")
    struct.pack_into("<H", exe, pe + 6, count + 1)
    struct.pack_into("<I", exe, opt + 8, u32(exe, opt + 8) + raw)        # initialized data
    struct.pack_into("<I", exe, opt + 56, up(base + len(body), align))   # size in memory
    struct.pack_into("<I", exe, opt + 64, 0)                             # checksum, only drivers need it
    struct.pack_into("<II", exe, opt + 112 + 2 * 8, base, len(body))
    open(path, "wb").write(exe)


main(sys.argv[1], sys.argv[2:])
