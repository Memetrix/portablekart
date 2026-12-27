"""Packs what the page downloads: a kit for each game, link-order.js, config.js (sizes and SHA-256)."""
import gzip, hashlib, io, json, os, sys, tarfile
P = os.path.abspath(os.path.dirname(os.path.abspath(__file__)) + "/../.."); O = P + "/docs"
sys.path.insert(0, P + "/tools/nds")
from rom import MKDS_USA_SHA1, NITRO_SHA1
VERSION = "0.4"
GAMES = [("kit/kit.tar.gz", P, {"name": "PortableKart", "folder": "PORTABLEKART", "zip": "PortableKart.zip", "sha1": MKDS_USA_SHA1, "bytes": 33554432}),
         ("kit/kit-nitro.tar.gz", P + "/build/nitro", {"name": "PortableKart Nitro", "folder": "CTGPNITRO", "zip": "PortableKart-Nitro.zip", "sha1": NITRO_SHA1, "bytes": 42565712})]
R = {"rom.py": "tools/nds/rom.py", "recomp.py": "tools/recomp/recomp.py", "cpu.py": "tools/recomp/cpu.py", "hle.json": "tools/recomp/hle.json",
     "race_only.txt": "tools/recomp/race_only.txt", "race_hot.ld": "tools/recomp/race_hot.ld", "seeds.csv": "tools/recomp/seeds.csv", "hot.txt": "tools/recomp/hot.txt",
     "sites.tsv": "tools/recomp/sites.tsv", "branches.tsv": "tools/recomp/branches.tsv"}
src = sorted(f for f in os.listdir(P + "/runtime/src") if f.endswith(".c") and f != "render3d_soft.c")
rt = ["rt/runtime/src/" + f[:-2] + ".o" for f in src] + ["rt/runtime/psp/" + f + ".o" for f in
      "main render3d_ge obj_ge bg_ge radar ui net_psp audio hud_up mic memstub crash/MkdsCrash net/MkdsNet".split()]
os.makedirs(O + "/kit", exist_ok=True)
for kit, T, game in GAMES:
    K = T + "/build/kit"; S = T + "/build/psp"
    for r in rt: assert os.path.exists(K + "/" + r), r
    items = []
    for d, _, fs in os.walk(K):
        for f in fs:
            p = os.path.join(d, f); items.append((os.path.relpath(p, K), p))
    items += [("recomp/" + k, T + "/" + v) for k, v in R.items()]
    items += [("pack/PARAM.SFO", S + "/PARAM.SFO"), ("pack/net.prx", S + "/net.prx"), ("pack/pk_nodes.txt", S + "/pk_nodes.txt"),
              ("pack/ICON0.PNG", P + "/assets/xmb/ICON0.PNG"), ("pack/PIC1.PNG", P + "/assets/xmb/PIC1.PNG")]
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode="w", format=tarfile.USTAR_FORMAT) as t:
        for n, p in sorted(items):
            i = tarfile.TarInfo(n); d = open(p, "rb").read(); i.size = len(d); t.addfile(i, io.BytesIO(d))
    open(O + "/" + kit, "wb").write(gzip.compress(b.getvalue(), 9, mtime=0))
    game["kit"] = kit
    game["eboot"] = hashlib.sha256(open(S + "/EBOOT.PBP", "rb").read()).hexdigest()
libs = "-lpspgum -lpspgu -lpspaudio -lpspctrl -lpsputility -lpsppower -lpsprtc -lpspdisplay -lpspge -lpspdebug -lm -lpspsdk -lc -lpspuser -lpspkernel " \
       "-lgcc -lm --start-group -lpthreadglue -lpthread -lcglue -lc --end-group -lpsputility -lpsprtc -lpspnet_inet -lpspnet_resolver -lpspsdk -lpspmodinfo -lpspuser -lgcc"
open(O + "/link-order.js", "w").write("const LINK_RUNTIME = " + json.dumps(rt) + ";\nconst LINK_IMPORTS = " + json.dumps(open(P + "/runtime/psp/imports.txt").read().split()) + ";\nconst LINK_LIBS = " + json.dumps(libs.split()) + ";\n")
files = {}
for n in [k for k, _, _ in GAMES] + [f"tools/{t}.wasm" for t in ("cc1", "as", "ld", "fixup", "strip")]:
    d = open(O + "/" + n, "rb").read(); files[n] = [len(d), hashlib.sha256(d).hexdigest()]
open(O + "/config.js", "w").write("// Generated: the games the page builds (the dump's SHA-1, the finished EBOOT.PBP every correct build gives) and the files it downloads (size, SHA-256).\n"
  "const PK = " + json.dumps({"version": VERSION, "games": [g for _, _, g in GAMES], "files": files}, indent=1) + ";\n")
print(open(O + "/config.js").read())
