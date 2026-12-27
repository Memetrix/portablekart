#!/usr/bin/env python3
"""Nintendo DS ROM reader: header, ARM9 static module (+autoloads), overlays, file system.

Everything here works on the player's own image at build time; nothing it produces is committed.

    python3 tools/nds/rom.py rom/mkds.nds extracted/     # writes code/ and fs/ under extracted/
    python3 tools/nds/rom.py rom/mkds.nds extracted/ --code     # code/ only (all a build needs)
"""
import hashlib
import json
import os
import struct
import sys

# Mario Kart DS (USA), the only image this project targets.
MKDS_USA_SHA1 = "691e00d9a5dd80b04f80cc7559503e8b06848785"
# The same game with the CTGP Nitro 1.1.0 mod, as its players have it (built with nitro/port.patch).
NITRO_SHA1 = "7d8f153791fb55acc766907cf5a911090a1c0e7a"
# Seven of the mod's hooks change sp or return past their call, which the recompiler's calls cannot express: the
# same jumps in a form it can (address, the mod's word, ours). runtime/src/frame.c does it for the interpreter.
NITRO_EDITS = [(0x02062468, 0xEB05E0E9, 0xEA05E0E9), (0x020BC3B0, 0xEB0478A5, 0xEA0478A5), (0x020BC3C4, 0xEB0478A9, 0xEA0478A9),
               (0x021DA460, 0xE24DD004, 0xE1A00000), (0x021DA66C, 0xE12FFF1E, 0xEAFB8750), (0x021DA678, 0xE12FFF1E, 0xEAFB8753),
               (0x021DA778, 0xE28DD004, 0xE1A00000)]

NITROCODE = 0xDEC00621


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def blz_decompress(data):
    """Backward LZ ("BLZ") as used by the NitroSDK for static modules and overlays."""
    data = bytearray(data)
    inf = u32(data, len(data) - 8)
    extra = u32(data, len(data) - 4)
    if extra == 0:
        return bytes(data)
    enc_len = inf & 0xFFFFFF
    hdr_len = inf >> 24
    out = bytearray(len(data) + extra)
    out[: len(data)] = data
    src = len(data) - hdr_len
    dst = len(out)
    end = len(data) - enc_len
    while src > end:
        src -= 1
        flags = data[src]
        for _ in range(8):
            if src <= end:
                break
            if flags & 0x80:
                src -= 2
                pair = data[src] | (data[src + 1] << 8)
                n = (pair >> 12) + 3
                disp = (pair & 0xFFF) + 3
                for _ in range(n):
                    dst -= 1
                    out[dst] = out[dst + disp]
            else:
                src -= 1
                dst -= 1
                out[dst] = data[src]
            flags = (flags << 1) & 0xFF
    return bytes(out)


class Rom:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        self.sha1 = hashlib.sha1(d).hexdigest()
        self.title = d[0:12].rstrip(b"\0").decode("ascii")
        self.gamecode = d[12:16].decode("ascii")
        self.arm9_off, self.arm9_entry, self.arm9_addr, self.arm9_size = struct.unpack_from("<4I", d, 0x20)
        self.arm7_off, self.arm7_entry, self.arm7_addr, self.arm7_size = struct.unpack_from("<4I", d, 0x30)
        self.fnt_off, self.fnt_size, self.fat_off, self.fat_size = struct.unpack_from("<4I", d, 0x40)
        self.ovt9_off, self.ovt9_size, self.ovt7_off, self.ovt7_size = struct.unpack_from("<4I", d, 0x50)
        self.fat = [struct.unpack_from("<2I", d, self.fat_off + 8 * i) for i in range(self.fat_size // 8)]

    # --- ARM9 static module ---------------------------------------------------------------

    def arm9(self):
        """Returns (static module decompressed, module params dict)."""
        d = self.data
        raw = bytearray(d[self.arm9_off : self.arm9_off + self.arm9_size])
        footer = self.arm9_off + self.arm9_size
        assert u32(d, footer) == NITROCODE, "no NitroCode footer after ARM9"
        mp_off = u32(d, footer + 4)
        names = ["autoload_list", "autoload_list_end", "autoload_start", "bss_start", "bss_end",
                 "compressed_end", "sdk_version", "magic1", "magic2"]
        mp = dict(zip(names, struct.unpack_from("<9I", raw, mp_off)))
        mp["offset"] = mp_off
        if mp["compressed_end"]:
            cend = mp["compressed_end"] - self.arm9_addr
            dec = blz_decompress(raw[:cend])
            raw = bytearray(dec + raw[cend:])
        return bytes(raw), mp

    def arm9_segments(self):
        """Static module split into the parts the SDK's crt0 places in memory.

        Returns [(name, address, bytes, bss_size)]: the main segment at 0x02000000 and each autoload
        (ITCM, DTCM, ...) at its run address.
        """
        code, mp = self.arm9()
        base = self.arm9_addr
        auto_start = mp["autoload_start"] - base
        segs = [("arm9_main", base, code[:auto_start], mp["bss_end"] - mp["bss_start"])]
        lst = mp["autoload_list"] - base
        end = mp["autoload_list_end"] - base
        src = auto_start
        i = 0
        while lst < end:
            addr, size, bss = struct.unpack_from("<3I", code, lst)
            segs.append((f"arm9_autoload{i}", addr, code[src : src + size], bss))
            src += size
            lst += 12
            i += 1
        return segs

    # --- Overlays ------------------------------------------------------------------------

    def overlays9(self):
        out = []
        for i in range(self.ovt9_size // 32):
            e = struct.unpack_from("<8I", self.data, self.ovt9_off + 32 * i)
            ov = dict(zip(["id", "addr", "size", "bss", "sinit_start", "sinit_end", "file_id", "flags"], e))
            start, end = self.fat[ov["file_id"]]
            body = self.data[start:end]
            if ov["flags"] & 0x01000000:
                body = blz_decompress(body[: ov["flags"] & 0xFFFFFF])
            ov["body"] = body
            out.append(ov)
        return out

    # --- File system ---------------------------------------------------------------------

    def files(self):
        """Yields (path, file_id) for every named file."""
        d = self.data
        base = self.fnt_off

        def walk(dir_id, prefix):
            off, first_id, _ = struct.unpack_from("<IHH", d, base + 8 * (dir_id & 0xFFF))
            p = base + off
            fid = first_id
            while True:
                t = d[p]
                p += 1
                if t == 0:
                    break
                n = t & 0x7F
                name = d[p : p + n].decode("latin-1")
                p += n
                if t & 0x80:
                    sub = u16(d, p)
                    p += 2
                    yield from walk(sub, prefix + name + "/")
                else:
                    yield prefix + name, fid
                    fid += 1

        yield from walk(0xF000, "")

    def file(self, fid):
        s, e = self.fat[fid]
        return self.data[s:e]


def edited(sha1, addr, body):
    if sha1 != NITRO_SHA1:
        return body
    body = bytearray(body)
    for at, old, new in NITRO_EDITS:
        if addr <= at < addr + len(body):
            assert u32(body, at - addr) == old, f"{at:08X}"
            struct.pack_into("<I", body, at - addr, new)
    return bytes(body)


def main():
    rom = Rom(sys.argv[1])
    out = sys.argv[2]
    print(f"{rom.title} {rom.gamecode} sha1 {rom.sha1}")
    if rom.sha1 not in (MKDS_USA_SHA1, NITRO_SHA1):
        print("warning: not the Mario Kart DS (USA) image this project targets")
    os.makedirs(f"{out}/code", exist_ok=True)
    meta = {"sha1": rom.sha1, "arm9_entry": rom.arm9_entry, "segments": [], "overlays": []}
    _, mp = rom.arm9()
    meta["module_params"] = {k: v for k, v in mp.items()}
    for name, addr, body, bss in rom.arm9_segments():
        with open(f"{out}/code/{name}.bin", "wb") as f:
            f.write(edited(rom.sha1, addr, body))
        meta["segments"].append({"name": name, "addr": addr, "size": len(body), "bss": bss})
        print(f"  {name:16s} {addr:08X} size {len(body):7X} bss {bss:6X}")
    for ov in rom.overlays9():
        name = f"ov9_{ov['id']:03d}"
        with open(f"{out}/code/{name}.bin", "wb") as f:
            f.write(ov["body"])
        m = {k: v for k, v in ov.items() if k != "body"}
        m["name"] = name
        meta["overlays"].append(m)
        print(f"  {name:16s} {ov['addr']:08X} size {len(ov['body']):7X} bss {ov['bss']:6X} "
              f"sinit {ov['sinit_start']:08X}-{ov['sinit_end']:08X}")
    nfiles = 0
    for path, fid in [] if "--code" in sys.argv else rom.files():  # (--code: the program only, no files)
        dst = f"{out}/fs/{path}"
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as f:
            f.write(rom.file(fid))
        nfiles += 1
    print(f"  {nfiles} files")
    with open(f"{out}/code/layout.json", "w") as f:
        json.dump(meta, f, indent=1)


if __name__ == "__main__":
    main()
