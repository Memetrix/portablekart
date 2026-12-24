"""Packs what the page downloads: kit/kit.tar.gz, link-order.js, config.js (sizes and SHA-256)."""
import gzip, hashlib, io, json, os, tarfile
P = os.path.abspath(os.path.dirname(os.path.abspath(__file__)) + "/../.."); K = P + "/build/kit"; O = P + "/docs"; S = P + "/build/psp"
os.makedirs(O + "/kit", exist_ok=True)
items = []
for d, _, fs in os.walk(K):
    for f in fs:
        p = os.path.join(d, f); items.append((os.path.relpath(p, K), p))
R = {"rom.py": "tools/nds/rom.py", "recomp.py": "tools/recomp/recomp.py", "cpu.py": "tools/recomp/cpu.py", "hle.json": "tools/recomp/hle.json",
     "race_only.txt": "tools/recomp/race_only.txt", "race_hot.ld": "tools/recomp/race_hot.ld", "seeds.csv": "tools/recomp/seeds.csv", "hot.txt": "tools/recomp/hot.txt",
     "sites.tsv": "tools/recomp/sites.tsv", "branches.tsv": "tools/recomp/branches.tsv"}
items += [("recomp/" + k, P + "/" + v) for k, v in R.items()]
items += [("pack/PARAM.SFO", S + "/PARAM.SFO"), ("pack/net.prx", S + "/net.prx"), ("pack/pk_nodes.txt", S + "/pk_nodes.txt"),
          ("pack/ICON0.PNG", P + "/assets/xmb/ICON0.PNG"), ("pack/PIC1.PNG", P + "/assets/xmb/PIC1.PNG")]
b = io.BytesIO()
with tarfile.open(fileobj=b, mode="w", format=tarfile.USTAR_FORMAT) as t:
    for n, p in sorted(items):
        i = tarfile.TarInfo(n); d = open(p, "rb").read(); i.size = len(d); t.addfile(i, io.BytesIO(d))
open(O + "/kit/kit.tar.gz", "wb").write(gzip.compress(b.getvalue(), 9, mtime=0))
src = sorted(f for f in os.listdir(P + "/runtime/src") if f.endswith(".c") and f != "render3d_soft.c")
rt = ["rt/runtime/src/" + f[:-2] + ".o" for f in src] + ["rt/runtime/psp/" + f + ".o" for f in
      "main render3d_ge obj_ge bg_ge radar ui net_psp audio hud_up mic memstub crash/MkdsCrash net/MkdsNet".split()]
for r in rt: assert os.path.exists(K + "/" + r), r
libs = "-lpspgum -lpspgu -lpspaudio -lpspctrl -lpsputility -lpsppower -lpsprtc -lpspdisplay -lpspge -lpspdebug -lm -lpspsdk -lc -lpspuser -lpspkernel " \
       "-lgcc -lm --start-group -lpthreadglue -lpthread -lcglue -lc --end-group -lpsputility -lpsprtc -lpspnet_inet -lpspnet_resolver -lpspsdk -lpspmodinfo -lpspuser -lgcc"
open(O + "/link-order.js", "w").write("const LINK_RUNTIME = " + json.dumps(rt) + ";\nconst LINK_IMPORTS = " + json.dumps(open(P + "/runtime/psp/imports.txt").read().split()) + ";\nconst LINK_LIBS = " + json.dumps(libs.split()) + ";\n")
files = {}
for n in ["kit/kit.tar.gz"] + [f"tools/{t}.wasm" for t in ("cc1", "as", "ld", "fixup", "strip")]:
    d = open(O + "/" + n, "rb").read(); files[n] = [len(d), hashlib.sha256(d).hexdigest()]
eb = hashlib.sha256(open(S + "/EBOOT.PBP", "rb").read()).hexdigest()
open(O + "/config.js", "w").write("// Generated: the files the page downloads (size, SHA-256) and the finished EBOOT.PBP every correct build gives.\n"
  "const PK = " + json.dumps({"version": "0.2", "dump": "691e00d9a5dd80b04f80cc7559503e8b06848785", "dumpBytes": 33554432, "eboot": eb, "files": files}, indent=1) + ";\n")
print(open(O + "/config.js").read())
