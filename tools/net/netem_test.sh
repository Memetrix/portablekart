#!/bin/zsh
# Lockstep under internet-like conditions: N host copies race through a local node that delays
# every packet by DELAY ms +- JITTER and drops LOSS of them. Prints per copy: desyncs, frames the
# race waited (US1, US2: the first copy's and the others' frame time in us, for unequal clocks), the input delay it settled at, and the race clock against the frames played.
#   tools/net/netem_test.sh [delay ms] [jitter ms] [loss 0..1] [copies] [frames]
cd "$(dirname "$0")/../.."
D=${1:-100}; J=${2:-30}; L=${3:-0.03}; N=${4:-2}; FR=${5:-6000}; PORT=31455
OUT=build/netem/d${D}_j${J}_l${L}_n${N}; rm -rf $OUT; mkdir -p $OUT
python3 server/pknode.py --port $PORT --db $OUT/node.sqlite --delay-ms $D --jitter-ms $J --loss $L > $OUT/node.log 2>&1 &
NODE=$!
sleep 1
python3 - $OUT/boot.txt <<'PY'
import sys
seq = "-:300,1:6,-:54,1:6,-:54,1:6,-:54,1:6,-:54,1:6,-:64,80:6,-:34,1:6,-:200"
with open(sys.argv[1], "w") as f:
    for item in seq.split(","):
        k, n = item.split(":"); f.write(f"{n} {0 if k == '-' else k}\n")
PY
PIDS=()
for i in $(seq 1 $N); do
  mkdir -p $OUT/c$i
  (cd $OUT/c$i && MKDS_FRAME_US=$([ $i = 1 ] && echo ${US1:-16715} || echo ${US2:-16715}) MKDS_NAME="COPY $i" MKDS_NET=127.0.0.1:$PORT MKDS_ROOM=quick MKDS_NET_BOT=1 MKDS_WMLOG=${WMLOG:-1} MKDS_ID=id.bin \
     ../../../../build/host/mkds ../../../../rom/mkds.nds -n $FR -i ../boot.txt -o . -s ${SHOT:-0} > log.txt 2>&1) &
  PIDS+=($!)
  sleep 1
done
for p in $PIDS; do wait $p; done
kill $NODE 2>/dev/null
python3 - $OUT $N <<'PY'
import re, sys
for i in range(1, int(sys.argv[2]) + 1):
    t = open(f"{sys.argv[1]}/c{i}/log.txt", errors="replace").read()
    st = int((re.findall(r"input delay (\d+) frames", t) or [0])[0])
    ch = [(int(a), int(b), int(w)) for a, b, w in re.findall(r"ds step (\d+): input delay \d+ -> (\d+).*?waited (\d+) frames", t)]
    end = int((re.findall(r"data sharing ends at step (\d+)", t) or re.findall(r"ds step (\d+)", t) or [0])[-1])
    # the delay averaged over the driving (from step 600, about GO), and over its first 5 s
    cur, at, total, first = st, 0, 0, 0
    for a, b, w in ch + [(end, 0, 0)]:
        for k in range(at, a):
            if k >= 600: total += cur; first += cur if k < 900 else 0
        cur, at = b, a
    n = max(1, end - 600)
    held = int((re.findall(r"held back (\d+)", t) or [0])[-1])
    wt = (re.findall(r"waited (\d+) frames", t) or [0])[-1]
    print(f"copy {i}: desync {t.count('DESYNC')}; start {st}, first 5 s {first / 300:.1f}, mean {total / n:.1f} frames = {total / n * 16.7:.0f} ms; last {cur}; waited {wt}, held back {held} of {end} steps")
PY
