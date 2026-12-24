// Runs one of the command line tools (built with Emscripten) once on an in-memory file system.
async function runTool(name, module, files, args, output) {
  importScripts('tools/' + name + '.js');
  const said = [];
  const tool = await self.createTool({
    print: t => said.push(t), printErr: t => said.push(t),
    instantiateWasm(imports, ready) { WebAssembly.instantiate(module, imports).then(i => ready(i, module), e => { self.postMessage({ error: name + ': ' + e.message }); }); return {}; }
  });
  for (const [path, data] of Object.entries(files)) {
    const dir = path.slice(0, path.lastIndexOf('/'));
    if (dir) tool.FS.mkdirTree('/w/' + dir);
    else tool.FS.mkdirTree('/w');
    tool.FS.writeFile('/w/' + path, data);
  }
  tool.FS.chdir('/w');
  const code = tool.callMain(args);
  if (code) throw new Error(name + ' failed (' + code + '): ' + said.slice(0, 5).join(' | '));
  return tool.FS.readFile('/w/' + output);
}
