importScripts('tool.js', 'link-order.js');
self.onmessage = async ({ data }) => {
  try {
    const files = { ...data.files };
    const gen = Object.keys(data.objects).sort().map(n => { const o = 'gen/' + n.replace(/\.c$/, '.o'); files[o] = data.objects[n]; return o; });
    const args = ['-EL', '-G', '0', '-o', 'pk.elf', 'crt/crt0.o', 'crt/crti.o', 'crt/crtbegin.o', ...LINK_IMPORTS.flatMap(n => ['-u', n]), '-Llib', '-zmax-page-size=128', ...gen, ...LINK_RUNTIME, ...LINK_LIBS, 'crt/crtend.o', 'crt/crtn.o'];
    const elf = await runTool('ld', data.ld, files, args, 'pk.elf');
    const fixed = await runTool('fixup', data.fixup, { 'pk.elf': elf }, ['pk.elf'], 'pk.elf');
    const out = await runTool('strip', data.strip, { 'pk.elf': fixed }, ['pk.elf', '-o', 'out.elf'], 'out.elf');
    self.postMessage({ result: out }, [out.buffer]);
  } catch (e) {
    self.postMessage({ error: 'Linking: ' + (e && e.message || e) });
  }
};
