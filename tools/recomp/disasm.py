#!/usr/bin/env python3
"""Quick disassembly for investigation: disasm.py extracted/code ADDR [arm|thumb] [count] [space]"""
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
import cpu
from recomp import load_spaces

lay, spaces = load_spaces(sys.argv[1])
a = int(sys.argv[2], 16)
th = len(sys.argv) > 3 and sys.argv[3] == "thumb"
n = int(sys.argv[4]) if len(sys.argv) > 4 else 20
sp = spaces[sys.argv[5] if len(sys.argv) > 5 else "main"]
for _ in range(n):
    ins = cpu.decode(sp.mem, a, th)
    if ins is None:
        break
    print(f"{a:08X}  {ins.raw:0{ins.size*2}X}  {ins.text}  [{ins.kind}]")
    a = ins.end
