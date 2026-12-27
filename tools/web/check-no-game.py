"""Looks for pieces of the game in what is published: every file (archives unpacked) against your dump and its
unpacked program, 16 bytes at a time.   python3 tools/web/check-no-game.py rom/mkds.nds extracted/code [rom/nitro.nds build/nitro/extracted/code]"""
import glob, gzip, io, os, subprocess, sys, tarfile, zipfile
import numpy as np

hay = []
for rom, code in zip(sys.argv[1::2], sys.argv[2::2]):
    hay += [(rom, open(rom, "rb").read())] + [(f, open(f, "rb").read()) for f in glob.glob(code + "/*.bin")]
index = [(n, h, np.unique(np.concatenate([np.frombuffer(h[o:o + (len(h) - o) // 8 * 8], "<u8") for o in range(8)]))) for n, h in hay]


def files():
    for f in subprocess.run(["git", "ls-files", "-co", "--exclude-standard"], capture_output=True, text=True).stdout.splitlines():
        d = open(f, "rb").read()
        yield f, d
        if f.endswith(".tar.gz"):
            with tarfile.open(fileobj=io.BytesIO(gzip.decompress(d))) as t:
                for m in t:
                    yield f + ":" + m.name, t.extractfile(m).read()
        elif f.endswith(".zip"):
            with zipfile.ZipFile(io.BytesIO(d)) as z:
                for n in z.namelist():
                    yield f + ":" + n, z.read(n)


def regular(b):
    """Counting or repeating values (alphabets, index tables, padding): every program has them."""
    for z in (1, 2, 4):
        v = [int.from_bytes(b[i:i + z], "little") for i in range(0, 16, z)]
        d = [(y - x) % (1 << 8 * z) for x, y in zip(v, v[1:])]
        if max(d.count(x) for x in d) >= len(d) - 2:
            return True
    return False


def known(v, k):
    at = np.searchsorted(v, k)
    at[at == len(v)] = 0
    return v[at] == k


seen = {}
found = count = plain = 0
for name, d in files():
    count += 1
    for shift in range(0, 16, 4):
        w = [(i, d[i:i + 16]) for i in range(shift, len(d) - 15, 16)]
        w = [(i, b) for i, b in w if len(set(b)) >= 8]
        if not w:
            continue
        k = np.array([int.from_bytes(b[:8], "little") for _, b in w], "<u8")
        k2 = np.array([int.from_bytes(b[8:], "little") for _, b in w], "<u8")
        for hn, h, v in index:
            for x in np.nonzero(known(v, k) & known(v, k2))[0]:
                key = (hn, w[x][1])
                j = seen[key] if key in seen else seen.setdefault(key, h.find(w[x][1]))
                if j >= 0 and regular(w[x][1]):
                    plain += 1
                elif j >= 0:
                    found += 1
                    print(f"{name} +{w[x][0]:#x} = {hn} +{j:#x}: {w[x][1].hex()}")
print(f"{count} files, {found} matching pieces ({plain} more are plain counting tables)")
