importScripts('tool.js');
self.onmessage = async ({ data }) => {
  try {
    const base = data.name.replace(/\.c$/, '');
    // (ggc-min-heapsize: the compiler never collects its garbage; the collector calls itself hundreds of levels deep,
    // more than the stack a worker gets on an iPhone. The output is the same.)
    // How far this file is, 0 to 1. Without -quiet the compiler names each function it has read (some 95 KB in all), then it thinks
    // for a while, then it writes the assembly, about three quarters the size of the C file. Only the page's percentage uses this.
    let read = 0, written = 0, told = 0;
    const heard = (fd, bytes) => {
      if (fd === 2) read += bytes; else written += bytes;
      if (performance.now() - told < 500) return;
      told = performance.now();
      self.postMessage({ note: written ? 0.4 + 0.55 * Math.min(1, written / (0.75 * data.source.length)) : 0.15 * Math.min(1, read / 95e3) });
    };
    const s = await runTool('cc1', data.cc1, { ...data.headers, ['gen/' + data.name]: data.source },
      ('-nostdinc -I gen_h -I gen -isystem gi -isystem si -DPSP=1 -D__PSP__=1 -D_PSP=1 -D__psp__=1 -D RT_TRUST_SITES -D _PSP_FW_VERSION=600 ' +
       'gen/' + data.name + ' -G 0 -dumpbase ' + data.name + ' -dumpbase-ext .c -march=allegrex -mhard-float -msingle-float -O2 -w -ffixed-23 ' +
       '-fno-strict-aliasing -fwrapv -ffp-contract=off --param ggc-min-heapsize=4000000 -o out.s').split(' '), 'out.s', heard);
    const o = await runTool('as', data.as, { 'out.s': s },
      ('-G 0 -EL -O2 -mabi=eabi -march=allegrex -mhard-float -msingle-float -o ' + base + '.o out.s').split(' '), base + '.o');
    self.postMessage({ result: o }, [o.buffer]);
  } catch (e) {
    self.postMessage({ error: data.name + ': ' + (e && e.message || e) });
  }
};
